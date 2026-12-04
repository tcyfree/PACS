"""Trace inventory and immutable MQSim input snapshots for the WL178 temperature replay."""
import importlib.util
from pathlib import Path
import shutil
import subprocess
import tempfile
import xml.etree.ElementTree as ET


REPO = Path(__file__).resolve().parents[1]
TRACE_ROOT = Path("/home/HDD/abtrace/Trace")
DIRECTORIES = ("sortedTrace", "24hour_200G", "trace/2024")
CONDITIONS = ("PT-25_RT85", "PT85_RT-25")
MODES = ("pacs-nowl", "pacs-full")
PE_LEVELS = (300, 1000, 3000, 5000)
OLDER_RUN = REPO / "outputs/mqsim-soml-read-pe300-invalid90-all-traces"
TIMESTAMP_INVENTORY = REPO / "outputs/hm0-trace-similarity"


def _legacy_runner():
    spec = importlib.util.spec_from_file_location("pacs_trace_replay", OLDER_RUN / "run_all.py")
    runner = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(runner)
    return runner


legacy = _legacy_runner()


def inventory():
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
            if identity in identities:
                sources[identities[identity]]["aliases"].append(str(path))
                continue
            if path.stem in sources:
                raise ValueError(f"Distinct source files have the same case name: {path.stem}")
            identities[identity] = path.stem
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


def _latencies(profile):
    values = [int(value) for value in profile.text.split()]
    if len(values) != 178 or min(values) <= 0:
        raise ValueError(f"Invalid WL178 timings in {profile.attrib}")
    return values


def _geometry(device, workload):
    value = lambda name: int(device.findtext(".//" + name))
    channels, chips, dies, planes, blocks, pages, size = map(value, (
        "Flash_Channel_Count", "Chip_No_Per_Channel", "Die_No_Per_Chip", "Plane_No_Per_Die",
        "Block_No_Per_Plane", "Page_No_Per_Block", "Page_Capacity"))
    if (device.findtext(".//Flash_Technology"), pages, size) != ("TLC", 534, 16384):
        raise ValueError("Expected 178 three-page TLC wordlines and 16 KiB pages")
    formula = device.findtext(".//Media_Latency_Model")
    if formula:
        if formula != "B47R_DIRECT_READ10_WRITE14_CONTINUOUS_PE" or any(device.find(".//" + tag) is not None for tag in
                ("Wordline_Program_Latencies", "Wordline_Program_Latencies_By_PE", "Wordline_Read_Latencies_By_PE")):
            raise ValueError("Expected the calibrated formula configuration without latency tables")
        program_mean = 1459571  # Mean of 178 rounded PE300 program times in ns, truncated by MQSim.
    else:
        write_profiles = device.findall(".//Wordline_Program_Latencies_By_PE/Profile")
        writes = {int(p.attrib["cycles"]): _latencies(p) for p in write_profiles}
        if set(writes) != set(PE_LEVELS) or len(write_profiles) != len(PE_LEVELS):
            raise ValueError("Expected four calibrated write P/E levels")
        reads = device.findall(".//Wordline_Read_Latencies_By_PE/Profile")
        actual = {(p.attrib["condition"], int(p.attrib["cycles"]), p.attrib["page_type"]) for p in reads}
        expected = {(cond, pe, page) for cond in CONDITIONS for pe in PE_LEVELS for page in ("LP", "MP", "UP")}
        if actual != expected or len(reads) != len(expected):
            raise ValueError("Expected read profiles for both temperatures, four P/E levels and three page types")
        for profile in reads:
            _latencies(profile)
        program_mean = sum(writes[PE_LEVELS[0]]) / 178
    total_planes = channels * chips * dies * planes
    percent = value("Preconditioning_Invalid_Physical_Page_Percentage")
    seed = value("Seed")
    limit = value("Block_PE_Cycles_Limit")
    starts = list(map(int, device.findtext(".//Initial_Block_PE_Range_Starts", "").split()))
    if (seed, starts, limit) != (321, [0, 1000, 3000, 5000], 10000):
        raise ValueError("Expected seed 321 and equal-probability block P/E ranges 0–999, 1000–2999, 3000–4999, 5000–9999")
    pages_per_plane = blocks * pages
    sectors = int(total_planes * pages_per_plane * (1 - float(device.findtext("Overprovisioning_Ratio")))) * (size // 512)
    settings = {
        "flash_channels": channels, "chips_per_channel": chips, "dies_per_chip": dies, "planes_per_die": planes,
        "blocks_per_plane": blocks, "pages_per_block": pages, "page_capacity_bytes": size, "logical_sectors": sectors,
        "flash_technology": "TLC", "wordline_timings": pages // 3, "pe_levels": list(PE_LEVELS),
        "initial_block_pe_seed": seed, "initial_block_pe_range_starts": starts, "block_pe_cycles_limit": limit,
        "initial_block_pe_distribution": "uniform choice of range, then uniform integer within that range",
        "program_mean_ns": program_mean,
        "device_data_caching": workload.findtext(".//Device_Level_Data_Caching_Mode"),
        "independent_wordline_multiplane": device.findtext("Independent_Wordline_Multiplane") == "true",
    }
    if formula:
        settings["media_latency_model"] = formula
    prefill = dict(target_percent=percent, planes=total_planes, pages_per_plane=pages_per_plane,
                   invalid_pages_per_plane=pages_per_plane * percent // 100)
    return settings, prefill


def snapshot_configs(out, formula_full=False):
    """Snapshot the executable, workload, normalization tool and both policies in both conditions."""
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
        if formula_full:
            model_dir = REPO / "src/nvm_chip/flash_memory"
            for source in (model_dir / "B47R_Latency_Model.cpp", model_dir / "B47R_Latency_Model.h",
                           model_dir / "B47R_Read_Coefficients.inc", REPO / "experiments/fit_b47r_read_latency.py",
                           REPO / "configs/wl178/direct-formula-fit.json"):
                target = folder / "model" / source.name
                _install(source, target)
                common_hashes["model/" + source.name] = legacy.hashfile(target)
        workload = ET.parse(folder / "workload.xml")
        signature = None
        for condition in CONDITIONS:
            policies, hashes = {}, dict(common_hashes)
            for mode in (("pacs-full",) if formula_full else MODES):
                filename = mode + ".xml"
                source = REPO / "configs/wl178" / ("pacs-full-formula.xml" if formula_full else filename)
                raw = source.read_bytes()
                tree = ET.fromstring(raw)
                device = tree.find("Device_Parameter_Set")
                temp_node = device.find(".//Read_Temperature_Condition")
                flag = device.find("PACS_Use_Average_Program_Latency")
                if device.findtext("PACS_Enabled") != "true" or flag.text != str(mode == "pacs-nowl").lower():
                    raise ValueError(f"Unexpected PACS policy in {source}")
                policies[mode] = {node.tag: node.text for node in device if node.tag.startswith("PACS_") or
                                  node.tag in ("Preconditioning_Invalid_Physical_Page_Percentage", "Workload_Intensity_Stats_Enabled")}
                original_tag = f"<Read_Temperature_Condition>{temp_node.text}</Read_Temperature_Condition>".encode()
                if raw.count(original_tag) != 1:
                    raise ValueError(f"Cannot isolate temperature selector in {source}")
                new_tag = f"<Read_Temperature_Condition>{condition}</Read_Temperature_Condition>".encode()
                derived = temp / filename
                derived.write_bytes(raw.replace(original_tag, new_tag))
                target = folder / condition / filename
                _install(derived, target)
                hashes[filename] = legacy.hashfile(target)
                temp_node.text = CONDITIONS[0]
                flag.text = "false"
                normalized_tree = ET.tostring(tree)
                if signature is not None and signature != normalized_tree:
                    raise ValueError("Active policies differ beyond temperature and PACS WL averaging")
                signature = normalized_tree
            settings, prefill = _geometry(device, workload)
            settings["read_temperature_condition"] = condition
            profiles[condition] = {"config_dir": str(folder / condition), "settings": settings, "prefill": prefill,
                                   "policy_options": policies, "template_sha256": hashes}
    return profiles


def prepare_inputs(out, formula_full=False):
    sources, empty = inventory()
    return sources, empty, snapshot_configs(out, formula_full)


def normalize(source, path, divisor, out, profile):
    """Scale arrival times for one normalized trace reused by all four configurations."""
    return legacy.normalized(source, Path(path), divisor, source["sort"], profile, Path(out))
