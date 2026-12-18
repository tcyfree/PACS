"""Trace inventory and immutable MQSim input snapshots for the WL178 temperature replay."""
from copy import deepcopy
import csv
import importlib.util
import math
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import xml.etree.ElementTree as ET

from wl178_replay_case import (AVERAGE_LATENCY_FLAG, DLV_POLICIES, LB_BEAM_POLICIES, LB_POLICIES, LB_RA_POLICIES,
                               LB_REMAINING_POLICIES, LB_SPACE_POLICIES, PACS_EXACT_MODEL, PACS_POLICIES,
                               coefficient_files, exact_average_latencies)


REPO = Path(__file__).resolve().parents[1]
TRACE_ROOT = Path("/home/HDD/abtrace/Trace")
DIRECTORIES = ("sortedTrace", "24hour_200G", "trace/2024")
CONDITIONS = ("PT-25_RT85", "PT85_RT-25")
DYNAMIC_SCENARIOS = {
    "S1": (85, -25),
    "S2": (-25, 85),
    "S3": (0, -25),
    "S4": (-25, 0),
    "S5": (85, -25, 85, -25),
    "S6": (-25, 0, 55, 85, 55, 0, -25),
}
TEMPERATURE_PROFILE = "temperature_profile.csv"
MODES = ("pacs-avg", "pacs-fine")  # Space is opt-in.
PE_LEVELS = (300, 1000, 3000, 5000)
FIXED_TEMPERATURE_PAIRS = ((-25, 85), (85, -25), (-25, -25), (55, 55), (0, 0), (85, 85))
FIXED_SCENARIOS = {f"PT{initial}_RT{operating}": (initial, operating)
                   for initial, operating in FIXED_TEMPERATURE_PAIRS}
OLDER_RUN = REPO / "outputs/mqsim-soml-read-pe300-invalid90-all-traces"
TIMESTAMP_INVENTORY = REPO / "outputs/hm0-trace-similarity"
WL178_TRACE_SET = REPO / "outputs/mqsim-soml-read-pe300-invalid90-lepa-pacs-1x/experiment.json"


def _legacy_runner():
    spec = importlib.util.spec_from_file_location("pacs_trace_replay", OLDER_RUN / "run_all.py")
    runner = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(runner)
    return runner


legacy = _legacy_runner()


def inventory(*, include_aliases=False):
    """Match the files present today against previously hashed and profiled source files."""
    indexed = legacy.load(OLDER_RUN / "raw-files.json")
    stats = {}
    for index in sorted(TIMESTAMP_INVENTORY.glob("*.json")):
        stats.update(legacy.load(index)["per_trace"])
    sources, empty, identities = {}, [], {}
    for dirname in DIRECTORIES:
        root = TRACE_ROOT / dirname
        if not root.is_dir():
            raise FileNotFoundError(root)
        for path in sorted(root.rglob("*"), key=lambda p: ("-" in p.name, str(p))):
            if not path.is_file() or path.suffix.lower() == ".py" or "ycsb" in str(path.relative_to(root)).lower():
                continue
            stat = path.stat()
            if not stat.st_size:
                empty.append(str(path))
                continue
            record = indexed.get(str(path))
            profile = stats.get(path.name)
            if record is None or profile is None or not record.get("sha256"):
                raise ValueError(f"Missing trace fingerprint or time-unit profile for {path}")
            if (record["size"], record["mtime_ns"]) != (stat.st_size, stat.st_mtime_ns):
                raise ValueError(f"Trace changed since fingerprinting: {path}")
            tick = profile["timestamp_tick_ns"]
            identity = record["sha256"], tick
            if not include_aliases and identity in identities:
                sources[identities[identity]]["aliases"].append(str(path))
                continue
            if path.stem in sources:
                raise ValueError(f"Distinct source files have the same case name: {path.stem}")
            identities.setdefault(identity, path.stem)
            sources[path.stem] = dict(record, path=str(path), tick_ns=tick, aliases=[],
                                      sort=bool(profile["timestamp_decreases"]),
                                      estimated_requests=profile["requests"])
    if not sources:
        raise ValueError("No nonempty traces found")
    return sources, empty


def _install(source, target):
    """Atomically install a snapshot or verify the bytes already installed on resume."""
    if target.exists():
        if legacy.hashfile(source) != legacy.hashfile(target):
            raise ValueError(f"Snapshot differs from the current experiment input: {target}")
        return
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=target.parent, delete=False) as handle:
        stage = Path(handle.name)
    try:
        shutil.copy2(source, stage)
        stage.replace(target)
    finally:
        stage.unlink(missing_ok=True)


def _geometry(device, workload, averages):
    value = lambda name: int(device.findtext(".//" + name))
    channels, chips, dies, planes, blocks, pages, size = map(value, (
        "Flash_Channel_Count", "Chip_No_Per_Channel", "Die_No_Per_Chip", "Plane_No_Per_Die",
        "Block_No_Per_Plane", "Page_No_Per_Block", "Page_Capacity"))
    if (device.findtext(".//Flash_Technology"), pages, size) != ("TLC", 534, 16384):
        raise ValueError("Expected 178 three-page TLC wordlines and 16 KiB pages")
    total_planes = channels * chips * dies * planes
    occupancy = device.findtext("Preconditioning_Physical_Page_Occupancy_Percentage")
    percent = int(occupancy) if occupancy is not None else value("Preconditioning_Invalid_Physical_Page_Percentage")
    seed = value("Seed")
    limit = value("Block_PE_Cycles_Limit")
    starts = list(map(int, device.findtext(".//Initial_Block_PE_Range_Starts", "").split()))
    if device.find(".//Initial_Block_PE_Cycles") is not None or (seed, starts, limit) != (321, [0, 1000, 3000, 5000], 10000):
        raise ValueError("Expected seed 321 and equal-probability block P/E ranges 0–999, 1000–2999, 3000–4999, 5000–9999")
    pages_per_plane = blocks * pages
    sectors = int(total_planes * pages_per_plane * (1 - float(device.findtext("Overprovisioning_Ratio")))) * (size // 512)
    settings = {
        "flash_channels": channels, "chips_per_channel": chips, "dies_per_chip": dies, "planes_per_die": planes,
        "blocks_per_plane": blocks, "pages_per_block": pages, "page_capacity_bytes": size, "logical_sectors": sectors,
        "flash_technology": "TLC", "wordline_timings": pages // 3, "pe_levels": list(PE_LEVELS),
        "initial_block_pe_seed": seed, "initial_block_pe_range_starts": starts, "block_pe_cycles_limit": limit,
        "initial_block_pe_distribution": "uniform choice of range, then uniform integer within that range",
        **averages,
        "media_latency_model": device.findtext(".//Media_Latency_Model"),
        "device_data_caching": workload.findtext(".//Device_Level_Data_Caching_Mode"),
        "independent_wordline_multiplane": device.findtext("Independent_Wordline_Multiplane") == "true",
    }
    prefill = dict(target_percent=percent, planes=total_planes, pages_per_plane=pages_per_plane)
    if occupancy is None:
        prefill["invalid_pages_per_plane"] = pages_per_plane * percent // 100
    else:
        prefill.update(occupied_pages_per_plane=pages_per_plane * percent // 100,
                       valid_user_data="All sectors referenced by reads in the normalized trace")
    return settings, prefill


def snapshot_configs(out, conditions=CONDITIONS, *, fixed_temperature=False, modes=None,
                     lb_space_lambda=1.0, lb_space_safe_blocks=100, lb_beam_width=4, lb_read_alpha=1.0,
                     pacs_space_lambda=1.0, pacs_space_safe_blocks=100, lb_decision_stats=False):
    """Snapshot the executable, workload, normalization tool and policy templates."""
    folder = Path(out).resolve() / "config"
    folder.mkdir(parents=True, exist_ok=True)
    for filename in ("MQSim", "workload.xml"):
        _install(REPO / filename, folder / filename)
    _install(OLDER_RUN / "trace_tools.cpp", folder / "trace_tools.cpp")
    profiles = {}
    with tempfile.TemporaryDirectory(dir=folder) as temp:
        temp = Path(temp)
        tool = temp / "trace_tools"
        subprocess.run(["c++", "-O2", "-std=c++17", str(folder / "trace_tools.cpp"), "-o", str(tool)], check=True)
        _install(tool, folder / "trace_tools")
        common_hashes = {f: legacy.hashfile(folder / f) for f in ("MQSim", "workload.xml", "trace_tools.cpp", "trace_tools")}
        source = REPO / "configs/wl178/pacs-fine.xml"
        template = ET.parse(source)
        device = template.find("Device_Parameter_Set")
        if (device.findtext("PACS_Enabled"), device.findtext(AVERAGE_LATENCY_FLAG), device.findtext(".//Media_Latency_Model")) != (
                "true", "false", PACS_EXACT_MODEL):
            raise ValueError(f"Unexpected PACS policy in {source}")

        coefficients = coefficient_files(device, source)
        snapshots = {}
        for tag, path in coefficients.items():
            relative = Path("coefficients") / path.name
            target = folder / relative
            _install(path, target)
            snapshots[tag] = target
            common_hashes[relative.as_posix()] = legacy.hashfile(target)
            device.find(".//" + tag).text = (Path("..") / relative).as_posix()
        averages = exact_average_latencies(snapshots)

        workload = ET.parse(folder / "workload.xml")
        for condition in conditions:
            tree = deepcopy(template)
            device = tree.find("Device_Parameter_Set")
            flash = device.find("Flash_Parameter_Set")
            temp_node = flash.find("Read_Temperature_Condition")
            sequence = DYNAMIC_SCENARIOS.get(condition)
            if fixed_temperature:
                initial, operating = FIXED_SCENARIOS[condition]
                flash.remove(temp_node)
                ET.SubElement(flash, "Temperature_Mode").text = "FIXED"
                ET.SubElement(flash, "Initial_Temperature").text = str(initial)
                ET.SubElement(flash, "Operating_Temperature").text = str(operating)
                device.find("Preconditioning_Invalid_Physical_Page_Percentage").tag = "Preconditioning_Physical_Page_Occupancy_Percentage"
                device.find("PACS_WL_Decision_Stats").text = "false"
            elif sequence:
                flash.remove(temp_node)
                ET.SubElement(flash, "Temperature_Mode").text = "DYNAMIC"
                ET.SubElement(flash, "Initial_Temperature").text = str(sequence[0])
                ET.SubElement(flash, "Temperature_Profile_File").text = TEMPERATURE_PROFILE
            else:
                temp_node.text = condition
            policies, hashes = {}, dict(common_hashes)
            default_modes = (*MODES, "baseline") if sequence else MODES
            for mode in (modes or default_modes):
                policy_tree = deepcopy(tree)
                policy_device = policy_tree.find("Device_Parameter_Set")
                if mode not in PACS_POLICIES:
                    for node in list(policy_device):
                        if node.tag.startswith("PACS_"):
                            policy_device.remove(node)
                    ET.SubElement(policy_device, "PACS_Enabled").text = "false"
                else:
                    policy_device.find(AVERAGE_LATENCY_FLAG).text = str(mode == "pacs-avg").lower()
                if mode == "qstr-med":
                    policy_device.find("QSTR_MED_Enabled").text = "true"
                elif mode == "slacker-wl":
                    ET.SubElement(policy_device, "Slacker_WL_Enabled").text = "true"
                elif mode in DLV_POLICIES:
                    ET.SubElement(policy_device, "DLV_Enabled").text = "true"
                    if mode == "dlv-lb":
                        ET.SubElement(policy_device, "DLV_Load_Balancing").text = "true"
                    if mode in ("dlv-gconly", "dlv-lb"):
                        ET.SubElement(policy_device, "DLV_GC_Only").text = "true"
                elif mode == "hsap":
                    ET.SubElement(policy_device, "HsaP_Enabled").text = "true"
                elif mode in LB_POLICIES:
                    ET.SubElement(policy_device, "LB_Enabled").text = "true"
                    if lb_decision_stats and mode in ("lb-avg", "lb-fine"):
                        ET.SubElement(policy_device, "LB_Decision_Stats").text = "true"
                    if mode == "lb-avg":
                        ET.SubElement(policy_device, "LB_Avg_Enabled").text = "true"
                    elif mode == "lb-fine" or mode in LB_SPACE_POLICIES:
                        ET.SubElement(policy_device, "LB_Fine_Enabled").text = "true"
                if mode == "pacs-fine-space" or mode in LB_SPACE_POLICIES:
                    if mode == "pacs-fine-space":
                        family, weight, safe = "PACS", pacs_space_lambda, pacs_space_safe_blocks
                    else:
                        family, weight, safe = "LB", lb_space_lambda, lb_space_safe_blocks
                    blocks = int(flash.findtext("Block_No_Per_Plane"))
                    trigger = max(10, int(float(device.findtext("GC_Exec_Threshold")) * blocks))
                    if not math.isfinite(weight) or weight < 0:
                        raise ValueError(f"{family} space lambda must be finite and nonnegative")
                    if not isinstance(safe, int) or not trigger < safe <= blocks:
                        raise ValueError(f"{family} safe blocks must be an integer in ({trigger}, {blocks}]")
                    ET.SubElement(policy_device, family + "_Fine_Space_Enabled").text = "true"
                    if mode in LB_REMAINING_POLICIES:
                        ET.SubElement(policy_device, "LB_Fine_Space_R_Enabled").text = "true"
                    if mode in LB_BEAM_POLICIES:
                        if type(lb_beam_width) is not int or not 1 <= lb_beam_width <= 2**32 - 1:
                            raise ValueError("LB beam width must be a positive unsigned integer")
                        ET.SubElement(policy_device, "LB_Fine_Space_Req_Enabled").text = "true"
                        ET.SubElement(policy_device, "LB_Beam_Width").text = str(lb_beam_width)
                    if mode in LB_RA_POLICIES:
                        if not math.isfinite(lb_read_alpha) or lb_read_alpha < 0:
                            raise ValueError("LB read alpha must be finite and nonnegative")
                        ET.SubElement(policy_device, "LB_Fine_Space_Req_RA_Enabled").text = "true"
                        if mode == "lb-fine-space-req-ra-v2":
                            ET.SubElement(policy_device, "LB_Fine_Space_Req_RA_V2_Enabled").text = "true"
                        elif mode == "lb-fine-space-req-ra-v3":
                            ET.SubElement(policy_device, "LB_Fine_Space_Req_RA_V3_Enabled").text = "true"
                        ET.SubElement(policy_device, "LB_Read_Alpha").text = str(lb_read_alpha)
                    ET.SubElement(policy_device, family + "_Space_Lambda").text = str(weight)
                    ET.SubElement(policy_device, family + "_Space_Safe_Blocks").text = str(safe)
                filename = mode + ".xml"
                policies[mode] = {node.tag: node.text for node in policy_device if
                                  node.tag.startswith(("PACS_", "HsaP_", "LB_", "Preconditioning_")) or
                                  node.tag in ("Slacker_WL_Enabled", "DLV_Enabled", "DLV_GC_Only", "DLV_Load_Balancing", "Workload_Intensity_Stats_Enabled")}
                if mode == "qstr-med":
                    policies[mode]["QSTR_MED_Enabled"] = "true"
                derived = temp / filename
                policy_tree.write(derived, encoding="utf-8", xml_declaration=True)
                target = folder / condition / filename
                _install(derived, target)
                hashes[filename] = legacy.hashfile(target)
            settings, prefill = _geometry(device, workload, averages)
            if fixed_temperature:
                settings.update(initial_temperature_c=initial, operating_temperature_c=operating)
            elif sequence:
                settings["temperature_sequence_c"] = list(sequence)
                settings["temperature_phase_timing"] = "Equal durations over the normalized trace arrival time span"
            else:
                settings["read_temperature_condition"] = condition
            profiles[condition] = {"config_dir": str(folder / condition), "settings": settings, "prefill": prefill,
                                   "policy_options": policies, "template_sha256": hashes}
    return profiles


def prepare_inputs(out, conditions=CONDITIONS, trace_names=None, *, fixed_temperature=False, all_traces=False, modes=None,
                   lb_space_lambda=1.0, lb_space_safe_blocks=100, lb_beam_width=4, lb_read_alpha=1.0,
                   pacs_space_lambda=1.0, pacs_space_safe_blocks=100, lb_decision_stats=False):
    sources, empty = inventory(include_aliases=all_traces)
    if trace_names is None and not all_traces and (fixed_temperature or any(condition in DYNAMIC_SCENARIOS for condition in conditions)):
        trace_names = legacy.load(WL178_TRACE_SET)["traces"]
    if trace_names is not None:
        unknown = set(trace_names) - sources.keys()
        if unknown:
            raise ValueError("Unknown traces: " + ", ".join(sorted(unknown)))
        sources = {name: sources[name] for name in trace_names}
    return sources, empty, snapshot_configs(out, conditions, fixed_temperature=fixed_temperature, modes=modes,
                                            lb_decision_stats=lb_decision_stats,
                                            lb_space_lambda=lb_space_lambda, lb_space_safe_blocks=lb_space_safe_blocks,
                                            lb_beam_width=lb_beam_width, lb_read_alpha=lb_read_alpha,
                                            pacs_space_lambda=pacs_space_lambda, pacs_space_safe_blocks=pacs_space_safe_blocks)


def materialize_dynamic_configs(condition, span_ns, profile, folder, scratch):
    """Create one shared temperature CSV and runnable XML for each policy."""
    sequence = DYNAMIC_SCENARIOS[condition]
    if span_ns < len(sequence):
        raise ValueError(f"Trace span of {span_ns} ns is too short for {condition}")
    staged = scratch / TEMPERATURE_PROFILE
    with staged.open("w", newline="") as file:
        writer = csv.writer(file, lineterminator="\n")
        writer.writerow(("Time_ns", "Temperature_C"))
        writer.writerows((span_ns * index // len(sequence), temp) for index, temp in enumerate(sequence))
    _install(staged, folder / TEMPERATURE_PROFILE)

    for mode in profile["policy_options"]:
        filename = mode + ".xml"
        template = Path(profile["config_dir"]) / filename
        tree = ET.parse(template)
        device = tree.find("Device_Parameter_Set")
        for tag, path in coefficient_files(device, template).items():
            device.find(".//" + tag).text = os.path.relpath(path, folder)
        staged = scratch / filename
        tree.write(staged, encoding="utf-8", xml_declaration=True)
        _install(staged, folder / filename)


def normalize(source, path, divisor, out, profile):
    """Scale arrival times for one normalized trace reused by all configurations."""
    return legacy.normalized(source, Path(path), divisor, source["sort"], profile, Path(out))
