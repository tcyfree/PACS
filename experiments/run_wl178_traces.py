"""Replay the WL178 fixed-temperature matrix or the historical temperature scenarios."""
import argparse
import csv
import fcntl
import hashlib
import json
import logging
import math
import os
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
from contextlib import ExitStack
from datetime import datetime, timezone
from pathlib import Path
from queue import Empty, SimpleQueue
import resource
import shutil
import tempfile
import time
import traceback

from wl178_replay_case import (BEAM_FIELDS, LB_BEAM_POLICIES, LB_DECISION_FIELDS, LB_RA_POLICIES, LB_REMAINING_POLICIES, LB_SPACE_POLICIES,
                               RA_FIELDS, RA_GROUP_FIELDS, READ_CONFLICT_FIELDS, REMAINING_FIELDS, REPLAY_POLICIES, run_case)
from wl178_replay_inputs import (CONDITIONS, DYNAMIC_SCENARIOS, FIXED_SCENARIOS, TEMPERATURE_PROFILE,
                                 materialize_dynamic_configs, normalize, prepare_inputs)


FACTORS = {"1": 1, "0.5": 2, "0.2": 5, "0.1": 10, "0.05": 20, "0.02": 50, "0.01": 100}
LEGACY_FACTORS = {factor: divisor for factor, divisor in FACTORS.items() if factor != "0.02"}
TEMPERATURE_EXPERIMENT_NAMES = {
    "PT0_RT0": "Same-temperature",
    "PT-25_RT85": "Low-to-High Cross-temperature",
    "PT85_RT-25": "High-to-Low Cross-temperature",
}
METRICS = ("average_read_latency_ms", "read_p99_latency_ms", "read_p999_latency_ms",
           "average_write_latency_ms", "p99_write_latency_ms", "p999_write_latency_ms")
OUTPUT = Path(__file__).resolve().parents[1] / "outputs/wl178-pacs-avg-fine-seed321-all-traces"
DYNAMIC_OUTPUT = OUTPUT.with_name("wl178-dynamic-temperature")
FIXED_OUTPUT = OUTPUT.with_name("wl178-fixed-temperature-random-pe")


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


def run_group(out, scratch, sources, profiles, name, factor, updates, case_pool=None, *, memory_samples=False):
    folder = group_dir(out, name, factor)
    folder.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=name + "-", dir=scratch) as work:
        temp = Path(work)
        trace = temp / (name + ".csv")
        meta = normalize(sources[name], trace, FACTORS[factor], out, next(iter(profiles.values())))
        if (folder / "input.json").exists() and read_json(folder / "input.json") != meta:
            raise ValueError(f"Normalized input differs for {name} at {factor}x")
        write_json(folder / "input.json", meta)

        def replay(condition, mode, config_dir):
            output = folder / condition / mode
            run_case(trace=trace, name=name, mode=mode, condition=condition, factor=factor,
                     config=config_dir / (mode + ".xml"),
                     workload=out / "config" / "workload.xml", simulator=out / "config" / "MQSim",
                     trace_tool=out / "config" / "trace_tools", meta=meta, output=output, scratch=temp,
                     memory_samples=memory_samples)
            updates.put((name, factor, condition, mode))

        futures = {}
        failures = []
        for condition, profile in profiles.items():
            scene = folder / condition
            config_dir = Path(profile["config_dir"])
            if condition in DYNAMIC_SCENARIOS:
                materialize_dynamic_configs(condition, meta["span_ns"], profile, scene, temp)
                config_dir = scene
            for mode in profile["policy_options"]:
                if case_pool is None:
                    try:
                        replay(condition, mode, config_dir)
                    except Exception:
                        failures.append(f"{condition}/{mode}\n{traceback.format_exc()}")
                else:
                    futures[case_pool.submit(replay, condition, mode, config_dir)] = (condition, mode)
        # Keep the shared normalized trace available for every submitted replay, including after a case fails.
        wait(futures)
        for future, (condition, mode) in futures.items():
            try:
                future.result()
            except Exception:
                failures.append(f"{condition}/{mode}\n{traceback.format_exc()}")
        if failures:
            raise RuntimeError("Failed replays:\n" + "\n".join(failures))


def write_csv(dest, header, rows):
    staged = dest.with_suffix(".csv.tmp")
    with staged.open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(header)
        writer.writerows(rows)
    staged.replace(dest)


def summary(out, completed, fixed=False, experiment_names=None):
    labels = ("trace", "interval_factor", "temperature", "policy")
    if experiment_names is not None:
        labels += ("experiment_name",)
    fixed_labels = ("initial_temperature_c", "operating_temperature_c", "initial_pe_map_fingerprint") if fixed else ()
    sample_fields = ("time_ns", "valid_pages", "cross_temperature_valid_pages", "cross_temperature_valid_page_ratio")
    plane_fields = ("Channel", "Chip", "Die", "Plane", "Host_Write_Pages", "GC_Count", "GC_Moved_Pages",
                    "Deferred_WL_Moved_Pages", "Free_Block_Count", "Min_Free_Block_Count", "Average_Free_Block_Count")
    space_fields = ("Space_Lambda", "Space_Safe_Blocks", "GC_Trigger_Blocks", "Space_Mean_Program_ns",
                    "Under_Threshold_Candidates", "Space_Changed_Selections")
    modes = {key[3] for key in completed}
    lb_fields = space_fields
    if modes.intersection(LB_REMAINING_POLICIES):
        lb_fields += REMAINING_FIELDS
    if modes.intersection(LB_BEAM_POLICIES):
        lb_fields += BEAM_FIELDS + READ_CONFLICT_FIELDS
    if modes.intersection(LB_RA_POLICIES):
        lb_fields += RA_FIELDS
    if "lb-fine-space-req-ra-v3" in modes:
        lb_fields += RA_GROUP_FIELDS

    def fields_for(family):
        return lb_fields if family == "lb" else space_fields

    balance_fields = ("host_write_page_transactions", "plane_write_jfi", "gc_executions", "gc_moved_pages",
                      "deferred_wl_moved_pages", "gc_moved_pages_per_gc", "gc_moved_pages_per_host_write")
    latencies, samples, decisions = [], [], []
    plane_rows, balance_rows = {}, {}
    order = {condition: i for i, condition in enumerate(experiment_names or FIXED_SCENARIOS)}
    for name, factor, condition, mode in sorted(completed, key=lambda k: (k[0], -float(k[1]), order[k[2]] if fixed else k[2], k[3])):
        item = read_json(group_dir(out, name, factor) / condition / mode / "metrics.json")
        prefix = (name, factor, condition, mode)
        if experiment_names is not None:
            prefix += (experiment_names[condition],)
        extra = ()
        if fixed:
            initial, operating = FIXED_SCENARIOS[condition]
            prefix += (initial, operating, item["initial_block_pe"]["map_fingerprint"])
            points = item["valid_page_temperature_samples"]
            extra = (item["gc_executions"], item["nand_read_pages"], item["nand_reads_without_pt"],
                     item["cross_temperature_read_ratio"], points[-1][sample_fields[-1]])
            samples.extend(prefix + tuple(point[field] for field in sample_fields) for point in points)
        if "lb_decisions" in item:
            decisions.append(prefix + (item["lb"]["Write_Pages"],)
                             + tuple(item["lb_decisions"].get(field) for field in LB_DECISION_FIELDS))
        family = mode.split("-")[0]
        plane_key = family + "_planes"
        if plane_key in item:
            plane_rows.setdefault(family, []).extend(prefix + tuple(plane[key] for key in plane_fields)
                                                     for plane in item[plane_key])
            counters = {**item.get(family, {}), **item.get("read_conflicts", {})}
            balance_rows.setdefault(family, []).append(
                prefix + tuple(item[key] for key in balance_fields) + (item["latency"]["average_write_latency_ms"],)
                + tuple(counters.get(key) for key in fields_for(family)))
        latencies.append(prefix + (item["reads"], item["writes"]) + tuple(item["latency"][key] for key in METRICS) + extra)
    extra_labels = ("gc_executions", "nand_read_pages", "nand_reads_without_pt", "cross_temperature_read_ratio_known_pt",
                    "final_cross_temperature_valid_page_ratio") if fixed else ()
    for family, rows in plane_rows.items():
        write_csv(out / f"{family}-plane-stats.csv", (*labels, *fixed_labels, *plane_fields), rows)
        write_csv(out / f"{family}-space-summary.csv", (*labels, *fixed_labels, *balance_fields,
                                                  "average_write_latency_ms", *fields_for(family)), balance_rows[family])
    if decisions:
        write_csv(out / "lb-decision-stats.csv", (*labels, *fixed_labels, "Write_Pages", *LB_DECISION_FIELDS), decisions)
    write_csv(out / "latency-summary.csv", (*labels, *fixed_labels, "reads", "writes", *METRICS, *extra_labels), latencies)
    if fixed:
        write_csv(out / "cross-temperature-valid-pages.csv", (*labels, *fixed_labels, *sample_fields), samples)


def find_completed(out, sources, profiles, factors, trace_factors=None):
    completed = set()
    for path in (out / "cases").glob("*/*x/*/*/metrics.json"):
        name, factor_label, condition, mode, _ = path.relative_to(out / "cases").parts
        factor = factor_label[:-1]
        if (name not in sources or factor not in factors or (trace_factors is not None and trace_factors.get(name) != factor)
                or condition not in profiles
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
        elif profiles[condition]["template_sha256"][mode + ".xml"] != record.get("config_sha256"):
            continue
        completed.add((name, factor, condition, mode))
    return completed


def schedule(out, jobs, sources, profiles, empty, factors, *, fixed=False, trace_factors=None,
             parallel_traces=False, experiment_names=None):
    scratch = out / "scratch"
    scratch.mkdir(exist_ok=True)
    conditions_and_policies = [(condition, mode) for condition, profile in profiles.items() for mode in profile["policy_options"]]
    completed = find_completed(out, sources, profiles, factors, trace_factors)
    names = sorted(sources, key=lambda n: (sources[n]["estimated_requests"], n))
    # Start some long traces early while shorter traces yield prompt results.
    order = []
    while names:
        order.append(names.pop())
        order.extend(names[:3])
        names = names[3:]
    groups = [(n, f) for f in factors for n in order if trace_factors is None or trace_factors[n] == f]
    total = len(groups) * len(conditions_and_policies)
    todo = [(n, f) for n, f in groups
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

    with ExitStack() as stack:
        case_pool = stack.enter_context(ThreadPoolExecutor(max_workers=jobs)) if fixed and not parallel_traces else None
        pool = stack.enter_context(ThreadPoolExecutor(max_workers=jobs))
        while todo or active:
            while todo and len(active) < jobs:
                running = {name for name, _, _ in active.values()}
                reserved = sum(size for _, _, size in active.values())
                budget = shutil.disk_usage(scratch).free - 3 * 1024 ** 3
                eligible = [(i, n, f, 2 * sources[n]["size"] + 16 * 1024 ** 2)
                            for i, (n, f) in enumerate(todo)
                            if (not parallel_traces or n not in running)
                            and 2 * sources[n]["size"] + 16 * 1024 ** 2 + reserved <= budget]
                if not eligible:
                    break
                i, name, factor, size = next((e for e in eligible if e[1] not in running), eligible[0])
                todo.pop(i)
                job = pool.submit(run_group, out, scratch, sources, profiles, name, factor, updates, case_pool,
                                  memory_samples=fixed)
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
                summary(out, completed, fixed, experiment_names)
                last_summary = now
    summary(out, completed, fixed, experiment_names)
    success = len(completed) == total and not errors
    report("complete" if success else "incomplete")
    return 0 if success else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--jobs", type=int, default=12)
    temperature = parser.add_mutually_exclusive_group()
    temperature.add_argument("--fixed-temperature", action="store_true",
                             help="Replay all six fixed temperature pairs with range-random initial block P/E")
    temperature.add_argument("--temperature-scenarios", nargs="+", choices=tuple(DYNAMIC_SCENARIOS),
                             help="Replay these dynamic scenarios at 1x with Baseline, PACS-Avg and PACS-Fine")
    parser.add_argument("--fixed-pairs", nargs="+", choices=tuple(FIXED_SCENARIOS),
                        help="Select temperature pairs for --fixed-temperature")
    parser.add_argument("--factors", nargs="+", choices=tuple(FACTORS), help="Select interarrival multipliers for every trace")
    parser.add_argument("--policies", nargs="+", choices=REPLAY_POLICIES,
                        help="Select the policies to replay in a separate experiment")
    parser.add_argument("--lb-decision-stats", action="store_true", help="Measure LB-Avg and LB-Fine page choices on the same candidate set")
    parser.add_argument("--lb-beam-width", type=int, help="Beam width for all Req policies (default 4)")
    parser.add_argument("--lb-read-alpha", type=float, help="Future read weight for all Req-RA versions (default 1)")
    parser.add_argument("--lb-space-lambda", type=float, help="LB-Fine-Space penalty weight (default 1)")
    parser.add_argument("--lb-space-safe-blocks", type=int, help="LB-Fine-Space free-block threshold (default 100)")
    parser.add_argument("--pacs-space-lambda", type=float, help="PACS-Fine-Space penalty weight (default 1)")
    parser.add_argument("--pacs-space-safe-blocks", type=int, help="PACS-Fine-Space free-block threshold (default 100)")
    traces = parser.add_mutually_exclusive_group()
    traces.add_argument("--trace", action="append", help="Select a trace by name, repeatable (fixed and dynamic default to the WL178 16-trace set at 1x)")
    traces.add_argument("--trace-at", nargs=2, metavar=("TRACE", "FACTOR"), action="append",
                        help="Select a trace with its original interarrival multiplier, repeatable")
    traces.add_argument("--all-traces", action="store_true",
                        help="Replay every nonempty non-YCSB trace file, with --jobs distinct traces in parallel")
    args = parser.parse_args()
    if args.lb_decision_stats and not {"lb-avg", "lb-fine"}.intersection(args.policies or ()):
        parser.error("--lb-decision-stats requires --policies with lb-avg or lb-fine")
    if args.lb_read_alpha is not None:
        if not set(LB_RA_POLICIES).intersection(args.policies or ()):
            parser.error("--lb-read-alpha requires --policies " + " or ".join(LB_RA_POLICIES))
        if not math.isfinite(args.lb_read_alpha) or args.lb_read_alpha < 0:
            parser.error("--lb-read-alpha must be finite and nonnegative")
    if args.lb_beam_width is not None:
        if not set(LB_BEAM_POLICIES).intersection(args.policies or ()):
            parser.error("--lb-beam-width requires --policies " + " or ".join(LB_BEAM_POLICIES))
        if not 1 <= args.lb_beam_width <= 2**32 - 1:
            parser.error("--lb-beam-width must be a positive unsigned integer")
    if ((args.lb_space_lambda is not None or args.lb_space_safe_blocks is not None)
            and not set(LB_SPACE_POLICIES).intersection(args.policies or ())):
        parser.error("LB space options require --policies with an LB space policy")
    if ((args.pacs_space_lambda is not None or args.pacs_space_safe_blocks is not None)
            and "pacs-fine-space" not in (args.policies or ())):
        parser.error("PACS space options require --policies pacs-fine-space")
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if args.fixed_pairs and not args.fixed_temperature:
        parser.error("--fixed-pairs requires --fixed-temperature")
    if args.factors and args.trace_at:
        parser.error("--factors and --trace-at cannot be combined")
    dynamic = args.temperature_scenarios is not None
    conditions, factors, default_output = CONDITIONS, LEGACY_FACTORS, OUTPUT
    if args.fixed_temperature:
        conditions = tuple(dict.fromkeys(args.fixed_pairs or FIXED_SCENARIOS))
        factors, default_output = {"1": FACTORS["1"]}, FIXED_OUTPUT
    elif dynamic:
        conditions, factors, default_output = tuple(dict.fromkeys(args.temperature_scenarios)), {"1": FACTORS["1"]}, DYNAMIC_OUTPUT
    if args.factors:
        factors = {factor: FACTORS[factor] for factor in dict.fromkeys(args.factors)}
    modes = tuple(dict.fromkeys(args.policies)) if args.policies else None
    if modes is not None:
        default_output = default_output.with_name(default_output.name + "-" + "-".join(modes))
    trace_factors = None
    if args.trace_at:
        trace_factors = dict(args.trace_at)
        if len(trace_factors) != len(args.trace_at) or any(factor not in FACTORS for factor in trace_factors.values()):
            parser.error("--trace-at requires one entry per trace and a factor in " + ", ".join(FACTORS))
        factors = {factor: FACTORS[factor] for factor in dict.fromkeys(trace_factors.values())}
    trace_names = list(trace_factors) if trace_factors is not None else args.trace
    experiment_names = ({condition: TEMPERATURE_EXPERIMENT_NAMES.get(condition, condition) for condition in conditions}
                        if args.fixed_pairs else None)
    out = (args.output or default_output).resolve()
    out.mkdir(parents=True, exist_ok=True)
    with (out / "run.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        logging.basicConfig(filename=out / "batch.log", format="%(asctime)s %(levelname)s %(message)s",
                            level=logging.INFO)
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
        try:
            sources, empty, profiles = prepare_inputs(out, conditions, trace_names, fixed_temperature=args.fixed_temperature,
                                                      all_traces=args.all_traces, modes=modes,
                                                      lb_decision_stats=args.lb_decision_stats,
                                                      lb_beam_width=args.lb_beam_width or 4,
                                                      lb_read_alpha=1.0 if args.lb_read_alpha is None else args.lb_read_alpha,
                                                      lb_space_lambda=1.0 if args.lb_space_lambda is None else args.lb_space_lambda,
                                                      lb_space_safe_blocks=100 if args.lb_space_safe_blocks is None else args.lb_space_safe_blocks,
                                                      pacs_space_lambda=1.0 if args.pacs_space_lambda is None else args.pacs_space_lambda,
                                                      pacs_space_safe_blocks=100 if args.pacs_space_safe_blocks is None else args.pacs_space_safe_blocks)
            expected = {"conditions": list(conditions), "interval_divisors": factors, "policies": list(profiles[conditions[0]]["policy_options"]),
                        "sources": sources, "empty_files": empty, "excluded": ["YCSB"],
                        "initial_pe": {"seed": 321, "inclusive_bands": [[0, 999], [1000, 2999], [3000, 4999], [5000, 9999]],
                                       "sampling": "Equal probability per band, uniform integer within band; one draw per physical block."},
                        "normalization": "Time = 1 + floor((timestamp - first_timestamp) * source_tick_ns / interval_divisor).",
                        "profiles": profiles}
            if args.fixed_temperature:
                expected["valid_page_temperature_sampling"] = "Time zero, approximately every 1% of the trace arrival span, and final simulation time."
            if trace_factors is not None:
                expected["trace_interval_factors"] = trace_factors
            if experiment_names is not None:
                expected["experiment_names"] = experiment_names
            if args.all_traces:
                expected["trace_selection"] = "Every nonempty non-YCSB trace file, including identical files under distinct names."
            identity = json.loads(json.dumps(expected, default=os.fspath))
            manifest = out / "experiment.json"
            if manifest.exists() and read_json(manifest) != identity:
                raise ValueError("Output manifest differs from current experiment inputs")
            if not manifest.exists():
                write_json(manifest, identity)
            logging.info("Starting %s with %d processes; PID %d", out, args.jobs, os.getpid())
            return schedule(out, args.jobs, sources, profiles, empty, factors,
                            fixed=args.fixed_temperature, trace_factors=trace_factors, parallel_traces=args.all_traces,
                            experiment_names=experiment_names)
        except BaseException:
            logging.exception("Batch stopped")
            raise


if __name__ == "__main__":
    raise SystemExit(main())
