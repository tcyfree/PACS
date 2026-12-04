"""Replay current 178-WL configurations under both read temperatures."""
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
from wl178_replay_inputs import CONDITIONS, normalize, prepare_inputs


FACTORS = {"1": 1, "0.5": 2, "0.2": 5, "0.1": 10, "0.05": 20, "0.01": 100}
METRICS = ("average_read_latency_ms", "read_p99_latency_ms", "read_p999_latency_ms",
           "average_write_latency_ms", "p99_write_latency_ms", "p999_write_latency_ms")
OUTPUT = Path("/home/HDD/Projects/PACS/MQSim/outputs/wl178-ldpc-random-pe-seed321-all-traces")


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
        meta = normalize(sources[name], trace, FACTORS[factor], out, profiles[CONDITIONS[0]])
        for condition in CONDITIONS:
            for mode in profiles[condition]["policy_options"]:
                case = folder / condition / mode
                run_case(trace=trace, name=name, mode=mode, condition=condition, factor=factor,
                         config=out / "config" / condition / (mode + ".xml"),
                         workload=out / "config" / "workload.xml", simulator=out / "config" / "MQSim",
                         trace_tool=out / "config" / "trace_tools", meta=meta, output=case, scratch=temp)
                updates.put((name, factor, condition, mode))
        write_json(folder / "input.json", meta)


def summary(out, completed):
    dest = out / "latency-summary.csv"
    staged = dest.with_suffix(".csv.tmp")
    with staged.open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(("trace", "interval_factor", "temperature", "policy", "reads", "writes", *METRICS))
        for name, factor, condition, mode in sorted(completed, key=lambda k: (k[0], -float(k[1]), k[2], k[3])):
            item = read_json(group_dir(out, name, factor) / condition / mode / "metrics.json")
            writer.writerow((name, factor, condition, mode, item["reads"], item["writes"],
                             *(item["latency"][key] for key in METRICS)))
    staged.replace(dest)


def find_completed(out, sources, modes):
    completed = set()
    for path in (out / "cases").glob("*/*x/*/*/metrics.json"):
        name, factor_label, condition, mode, _ = path.relative_to(out / "cases").parts
        factor = factor_label[:-1]
        if (name not in sources or factor not in FACTORS or condition not in CONDITIONS or mode not in modes):
            raise ValueError(f"Unexpected result at {path}")
        record = read_json(path)
        archive = path.with_name("result.xml.gz")
        if not archive.is_file() or sha256(archive) != record.get("result_xml_sha256"):
            logging.warning("Will rerun case with incomplete archive: %s", path.parent)
            continue
        completed.add((name, factor, condition, mode))
    return completed


def schedule(out, jobs, sources, profiles, empty):
    scratch = out / "scratch"
    scratch.mkdir(exist_ok=True)
    modes = tuple(profiles[CONDITIONS[0]]["policy_options"])
    completed = find_completed(out, sources, modes)
    total = len(sources) * len(FACTORS) * len(CONDITIONS) * len(modes)
    names = sorted(sources, key=lambda n: (sources[n]["estimated_requests"], n))
    # Start some long traces early while shorter traces yield prompt results.
    order = []
    while names:
        order.append(names.pop())
        order.extend(names[:3])
        names = names[3:]
    todo = [(n, f) for f in FACTORS for n in order
            if not (group_dir(out, n, f) / "input.json").exists() or
            any((n, f, c, m) not in completed for c in CONDITIONS for m in modes)]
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
                 "runs_by_condition": {c: sum(key[2] == c for key in completed) for c in CONDITIONS},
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
                summary(out, completed)
                last_summary = now
    summary(out, completed)
    success = len(completed) == total and not errors
    report("complete" if success else "incomplete")
    return 0 if success else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--formula-full", action="store_true", help="Use the calibrated B47R formulas with PACS-Full")
    parser.add_argument("--jobs", type=int, default=12)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    default_out = OUTPUT.with_name("wl178-direct-read10-write14-continuous-pe-pacs-full-seed321-all-traces") if args.formula_full else OUTPUT
    out = (args.output or default_out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    with (out / "run.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        logging.basicConfig(filename=out / "batch.log", format="%(asctime)s %(levelname)s %(message)s",
                            level=logging.INFO)
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
        try:
            sources, empty, profiles = prepare_inputs(out, args.formula_full)
            expected = {"conditions": list(CONDITIONS), "interval_divisors": FACTORS, "policies": list(profiles[CONDITIONS[0]]["policy_options"]),
                        "sources": sources, "empty_files": empty, "excluded": ["YCSB"],
                        "initial_pe": {"seed": 321, "inclusive_bands": [[0, 999], [1000, 2999], [3000, 4999], [5000, 9999]],
                                       "sampling": "Equal probability per band, uniform integer within band; one draw per physical block."},
                        "normalization": "Time = 1 + floor((timestamp - first_timestamp) * source_tick_ns / interval_divisor).",
                        "profiles": profiles}
            identity = json.loads(json.dumps(expected, default=os.fspath))
            manifest = out / "experiment.json"
            if manifest.exists() and read_json(manifest) != identity:
                raise ValueError("Output manifest differs from current experiment inputs")
            if not manifest.exists():
                write_json(manifest, identity)
            logging.info("Starting %s with %d processes; PID %d", out, args.jobs, os.getpid())
            return schedule(out, args.jobs, sources, profiles, empty)
        except BaseException:
            logging.exception("Batch stopped")
            raise


if __name__ == "__main__":
    raise SystemExit(main())
