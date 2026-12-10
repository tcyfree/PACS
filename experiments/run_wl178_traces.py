"""Replay the WL178 fixed-temperature matrix or the historical temperature scenarios."""
import argparse
import csv
import fcntl
import hashlib
import json
import logging
import os
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
from datetime import datetime, timezone
from pathlib import Path
from queue import Empty, SimpleQueue
import resource
import shutil
import tempfile
import time
import traceback

from wl178_replay_case import run_case
from wl178_replay_inputs import (CONDITIONS, DYNAMIC_SCENARIOS, FIXED_SCENARIOS, PE_LEVELS, TEMPERATURE_PROFILE,
                                 materialize_dynamic_configs, normalize, prepare_inputs)


FACTORS = {"1": 1, "0.5": 2, "0.2": 5, "0.1": 10, "0.05": 20, "0.01": 100}
METRICS = ("average_read_latency_ms", "read_p99_latency_ms", "read_p999_latency_ms",
           "average_write_latency_ms", "p99_write_latency_ms", "p999_write_latency_ms")
OUTPUT = Path(__file__).resolve().parents[1] / "outputs/wl178-pacs-avg-fine-seed321-all-traces"
DYNAMIC_OUTPUT = OUTPUT.with_name("wl178-dynamic-temperature")
FIXED_OUTPUT = OUTPUT.with_name("wl178-fixed-temperature")


def timestamp():
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def read_json(path):
    return json.loads(path.read_text())


def write_json(path, value):
    staged = path.with_suffix(".json.tmp")
    staged.write_text(json.dumps(value, indent=2, ensure_ascii=False, allow_nan=False) + "\n")
    staged.replace(path)


def sha256(path):
    with path.open("rb") as stream:
        digest = hashlib.sha256()
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def group_dir(out, name, factor):
    return out / "cases" / name / (factor + "x")


def run_group(out, scratch, sources, profiles, name, factor, updates):
    folder = group_dir(out, name, factor)
    folder.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=name + "-", dir=scratch) as work:
        temp = Path(work)
        trace = temp / (name + ".csv")
        meta = normalize(sources[name], trace, FACTORS[factor], out, next(iter(profiles.values())))
        for condition, profile in profiles.items():
            scene = folder / condition
            config_dir = Path(profile["config_dir"])
            if condition in DYNAMIC_SCENARIOS:
                materialize_dynamic_configs(condition, meta["span_ns"], profile, scene, temp)
                config_dir = scene
            for mode in profile["policy_options"]:
                case = scene / mode
                run_case(trace=trace, name=name, mode=mode, condition=condition, factor=factor,
                         config=config_dir / (mode + ".xml"),
                         workload=out / "config" / "workload.xml", simulator=out / "config" / "MQSim",
                         trace_tool=out / "config" / "trace_tools", meta=meta, output=case, scratch=temp)
                updates.put((name, factor, condition, mode))
        write_json(folder / "input.json", meta)


def write_csv(dest, header, rows):
    staged = dest.with_suffix(".csv.tmp")
    with staged.open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(header)
        writer.writerows(rows)
    staged.replace(dest)


def summary(out, completed, fixed=False):
    labels = ("trace", "interval_factor", "temperature", "policy")
    fixed_labels = ("initial_pe", "initial_temperature_c", "operating_temperature_c") if fixed else ()
    sample_fields = ("time_ns", "valid_pages", "cross_temperature_valid_pages", "cross_temperature_valid_page_ratio")
    latencies, samples = [], []
    order = {condition: i for i, condition in enumerate(FIXED_SCENARIOS)}
    for name, factor, condition, mode in sorted(completed, key=lambda k: (k[0], -float(k[1]), order[k[2]] if fixed else k[2], k[3])):
        item = read_json(group_dir(out, name, factor) / condition / mode / "metrics.json")
        temperature = condition.rsplit("_PE", 1)[0] if fixed else condition
        prefix = (name, factor, temperature, mode)
        extra = ()
        if fixed:
            initial, operating, pe = FIXED_SCENARIOS[condition]
            prefix += (pe, initial, operating)
            points = item["valid_page_temperature_samples"]
            extra = (item["gc_executions"], item["nand_read_pages"], item["nand_reads_without_pt"],
                     item["cross_temperature_read_ratio"], points[-1][sample_fields[-1]])
            samples.extend(prefix + tuple(point[field] for field in sample_fields) for point in points)
        latencies.append(prefix + (item["reads"], item["writes"]) + tuple(item["latency"][key] for key in METRICS) + extra)
    extra_labels = ("gc_executions", "nand_read_pages", "nand_reads_without_pt", "cross_temperature_read_ratio_known_pt",
                    "final_cross_temperature_valid_page_ratio") if fixed else ()
    write_csv(out / "latency-summary.csv", (*labels, *fixed_labels, "reads", "writes", *METRICS, *extra_labels), latencies)
    if fixed:
        write_csv(out / "cross-temperature-valid-pages.csv", (*labels, *fixed_labels, *sample_fields), samples)


def find_completed(out, sources, profiles, factors):
    completed = set()
    for path in (out / "cases").glob("*/*x/*/*/metrics.json"):
        name, factor_label, condition, mode, _ = path.relative_to(out / "cases").parts
        factor = factor_label[:-1]
        if (name not in sources or factor not in factors or condition not in profiles
                or mode not in profiles[condition]["policy_options"]):
            raise ValueError(f"Unexpected result at {path}")
        record = read_json(path)
        archive = path.with_name("result.xml.gz")
        if not archive.is_file() or sha256(archive) != record.get("result_xml_sha256"):
            logging.warning("Will rerun case with incomplete archive: %s", path.parent)
            continue
        if condition in DYNAMIC_SCENARIOS:
            profile = path.parent.parent / TEMPERATURE_PROFILE
            config = profile.with_name(mode + ".xml")
            if not profile.is_file() or sha256(profile) != record.get("temperature_profile_sha256"):
                continue
            if not config.is_file() or sha256(config) != record.get("config_sha256"):
                continue
        elif condition in FIXED_SCENARIOS and profiles[condition]["template_sha256"][mode + ".xml"] != record.get("config_sha256"):
            continue
        completed.add((name, factor, condition, mode))
    return completed


def schedule(out, jobs, sources, profiles, empty, factors):
    scratch = out / "scratch"
    scratch.mkdir(exist_ok=True)
    conditions_and_policies = [(condition, mode) for condition, profile in profiles.items() for mode in profile["policy_options"]]
    fixed = all(condition in FIXED_SCENARIOS for condition in profiles)
    completed = find_completed(out, sources, profiles, factors)
    total = len(sources) * len(factors) * len(conditions_and_policies)
    names = sorted(sources, key=lambda n: (sources[n]["estimated_requests"], n))
    # Start some long traces early while shorter traces yield prompt results.
    order = []
    while names:
        order.append(names.pop())
        order.extend(names[:3])
        names = names[3:]
    todo = [(n, f) for f in factors for n in order
            if not (group_dir(out, n, f) / "input.json").exists() or
            any((n, f, c, m) not in completed for c, m in conditions_and_policies)]
    state_path = out / "progress.json"
    prior = read_json(state_path) if state_path.exists() else {}
    start = prior.get("started_at", timestamp())
    active = {}
    errors = {}
    attempts = {}
    updates = SimpleQueue()
    last_summary = 0
    last_progress = 0

    def drain():
        while True:
            try:
                completed.add(updates.get_nowait())
            except Empty:
                return

    def report(status):
        drain()
        state = {"status": status, "started_at": start, "updated_at": timestamp(),
                 "jobs": jobs, "unique_traces": len(sources), "empty_files": empty,
                 "completed_runs": len(completed), "total_runs": total,
                 "runs_by_condition": {c: sum(key[2] == c for key in completed) for c in profiles},
                 "active_groups": [{"trace": n, "factor": f} for n, f, _ in active.values()],
                 "failed_groups": errors}
        write_json(state_path, state)
        logging.info("%s  %d/%d runs, %d active groups, %d failures",
                     status, len(completed), total, len(active), len(errors))

    with ThreadPoolExecutor(max_workers=jobs) as pool:
        while todo or active:
            while todo and len(active) < jobs:
                running = {name for name, _, _ in active.values()}
                reserved = sum(size for _, _, size in active.values())
                budget = shutil.disk_usage(scratch).free - 3 * 1024 ** 3
                eligible = [(i, n, f, 2 * sources[n]["size"] + 16 * 1024 ** 2)
                            for i, (n, f) in enumerate(todo)
                            if 2 * sources[n]["size"] + 16 * 1024 ** 2 + reserved <= budget]
                if not eligible:
                    break
                i, name, factor, size = next((e for e in eligible if e[1] not in running), eligible[0])
                todo.pop(i)
                job = pool.submit(run_group, out, scratch, sources, profiles, name, factor, updates)
                active[job] = (name, factor, size)
            if not active:
                report("waiting_for_scratch_space")
                time.sleep(30)
                continue
            ready, _ = wait(active, timeout=15, return_when=FIRST_COMPLETED)
            for job in ready:
                name, factor, _ = active.pop(job)
                try:
                    job.result()
                except Exception:
                    detail = traceback.format_exc()
                    logging.error("%s %sx\n%s", name, factor, detail)
                    key = name + "@" + factor
                    attempts[key] = attempts.get(key, 0) + 1
                    if attempts[key] < 2:
                        todo.append((name, factor))
                    else:
                        errors[key] = detail
            drain()
            now = time.monotonic()
            if now - last_progress >= 25:
                report("running")
                last_progress = now
            if now - last_summary >= 180:
                summary(out, completed, fixed)
                last_summary = now
    summary(out, completed, fixed)
    success = len(completed) == total and not errors
    report("complete" if success else "incomplete")
    return 0 if success else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--jobs", type=int, default=12)
    temperature = parser.add_mutually_exclusive_group()
    temperature.add_argument("--fixed-temperature", action="store_true",
                             help="Replay all six fixed temperature pairs and four initial P/E levels at 1x")
    temperature.add_argument("--temperature-scenarios", nargs="+", choices=tuple(DYNAMIC_SCENARIOS),
                             help="Replay these dynamic scenarios at 1x with Baseline, PACS-Avg and PACS-Fine")
    parser.add_argument("--trace", action="append", help="Select a trace by name, repeatable (fixed and dynamic default to the WL178 16-trace set)")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    dynamic = args.temperature_scenarios is not None
    conditions, factors, default_output = CONDITIONS, FACTORS, OUTPUT
    if args.fixed_temperature:
        conditions, factors, default_output = tuple(FIXED_SCENARIOS), {"1": FACTORS["1"]}, FIXED_OUTPUT
    elif dynamic:
        conditions, factors, default_output = tuple(dict.fromkeys(args.temperature_scenarios)), {"1": FACTORS["1"]}, DYNAMIC_OUTPUT
    out = (args.output or default_output).resolve()
    out.mkdir(parents=True, exist_ok=True)
    with (out / "run.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        logging.basicConfig(filename=out / "batch.log", format="%(asctime)s %(levelname)s %(message)s",
                            level=logging.INFO)
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
        try:
            sources, empty, profiles = prepare_inputs(out, conditions, args.trace)
            expected = {"conditions": list(conditions), "interval_divisors": factors, "policies": list(profiles[conditions[0]]["policy_options"]),
                        "sources": sources, "empty_files": empty, "excluded": ["YCSB"],
                        "initial_pe": {"seed": 321, "inclusive_bands": [[0, 999], [1000, 2999], [3000, 4999], [5000, 9999]],
                                       "sampling": "Equal probability per band, uniform integer within band; one draw per physical block."},
                        "normalization": "Time = 1 + floor((timestamp - first_timestamp) * source_tick_ns / interval_divisor).",
                        "profiles": profiles}
            if args.fixed_temperature:
                expected["initial_pe"] = {"seed": 321, "cycles": list(PE_LEVELS),
                                          "sampling": "Every physical block starts at the same P/E in a run. Erases advance the block counter."}
                expected["valid_page_temperature_sampling"] = "Time zero, approximately every 1% of the trace arrival span, and final simulation time."
            identity = json.loads(json.dumps(expected, default=os.fspath))
            manifest = out / "experiment.json"
            if manifest.exists() and read_json(manifest) != identity:
                raise ValueError("Output manifest differs from current experiment inputs")
            if not manifest.exists():
                write_json(manifest, identity)
            logging.info("Starting %s with %d processes; PID %d", out, args.jobs, os.getpid())
            return schedule(out, args.jobs, sources, profiles, empty, factors)
        except BaseException:
            logging.exception("Batch stopped")
            raise


if __name__ == "__main__":
    raise SystemExit(main())
