import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from fractions import Fraction
import gzip
import json
from pathlib import Path
import shutil
import sys
from tempfile import TemporaryDirectory
from xml.etree import ElementTree as ET

import numpy as np


EXPERIMENTS = Path(__file__).resolve().parent.parent
OUTPUT = EXPERIMENTS / 'mqsim-soml-read-pe300-read-parallelism-single-die'
sys.path.insert(0, str(EXPERIMENTS / 'mqsim-soml-read-wl178-no-cache-intensity'))
import run_experiment as intensity
from report_pe300 import table
from scale_traces import file_sha256, write_json


REFERENCE = EXPERIMENTS / 'mqsim-soml-read-wl178-no-cache-intensity-pe300'
MODES = {'baseline': None, 'pacs-nowl': 'PACS', 'pacs-full': 'PACS', 'pacs-read-aware': 'PACS'}


def read_json(path):
    return json.loads(path.read_text())


def prepare_trace_input(name, factors, directory):
    original = factors['1']
    target = directory / f'{name}.csv'
    if not target.is_file():
        source = Path(original['path'])
        with TemporaryDirectory(prefix=f'.{name}-', dir=directory) as workdir:
            staged = Path(workdir) / target.name
            if source.is_file():
                shutil.copyfile(source, staged)
            else:
                backups = [(int(factor), entry) for factor, entry in factors.items()
                           if factor != '1' and Path(entry['path']).is_file()]
                assert backups, f'Trace input unavailable for {name}'
                factor, backup = min(backups, key=lambda item: item[0])
                source = Path(backup['path'])
                assert file_sha256(source) == backup['sha256'], source
                origin = original['first_timestamp_ns']
                with source.open('rb') as scaled, staged.open('wb') as restored:
                    for line in scaled:
                        timestamp, space, payload = line.partition(b' ')
                        offset, remainder = divmod(int(timestamp) - origin, factor)
                        assert space and remainder == 0, source
                        restored.write(str(origin + offset).encode('ascii') + space + payload)
            assert file_sha256(staged) == original['sha256'], name
            staged.replace(target)
    assert file_sha256(target) == original['sha256'], name
    return target


def effective_write_counts(path, sectors_per_page, last_lba):
    writes = multipage = pages = remapped = 0
    with path.open('rb') as trace:
        for _, _, sector, length, operation in map(bytes.split, trace):
            if operation == b'1':
                continue
            assert operation == b'0'
            lba = int(sector)
            # The trace flow maps out-of-range starting LBAs into its logical address space.
            if lba > last_lba:
                lba %= last_lba
                remapped += 1
            page_count = (lba % sectors_per_page + int(length) + sectors_per_page - 1) // sectors_per_page
            writes += 1
            multipage += page_count > 1
            pages += page_count
    return writes, {'multipage_writes': multipage, 'write_pages': pages, 'remapped_writes': remapped}


def setup(simulator):
    reference = read_json(REFERENCE / 'experiment.json')
    template = OUTPUT / 'template'
    template.mkdir(parents=True, exist_ok=True)
    for filename in ('ssdconfig.xml', 'workload.xml'):
        if not (template / filename).is_file():
            shutil.copy2(REFERENCE / 'template' / filename, template / filename)
        assert file_sha256(template / filename) == reference['template_sha256'][filename]
    binary = template / 'MQSim'
    if not binary.is_file():
        shutil.copy2(simulator or OUTPUT.parents[1] / 'MQSim', binary)
    if simulator:
        assert file_sha256(simulator) == file_sha256(binary), 'Simulator differs from the recorded binary'

    device = ET.parse(template / 'ssdconfig.xml')
    workload = ET.parse(template / 'workload.xml')
    assert device.findtext('.//Die_No_Per_Chip') == '1' and workload.findtext('.//Die_IDs') == '0'
    assert len(workload.findall('.//Die_IDs')) == 1
    blocks_per_plane = int(device.findtext('.//Block_No_Per_Plane'))
    sectors_per_page = int(device.findtext('.//Page_Capacity')) // 512
    sectors_per_plane = int(blocks_per_plane * int(device.findtext('.//Page_No_Per_Block')) * sectors_per_page
                            * (1 - Fraction(device.findtext('.//Overprovisioning_Ratio'))))
    resources = {axis: len(workload.findtext('.//' + axis + '_IDs').split(','))
                 for axis in ('Channel', 'Chip', 'Die', 'Plane')}
    logical_sectors = sectors_per_plane
    for count in resources.values():
        logical_sectors *= count
    trace_manifest = REFERENCE / reference['trace_manifest']
    assert file_sha256(trace_manifest) == reference['trace_manifest_sha256']
    inputs = read_json(trace_manifest)['traces']
    traces = {name: factors['1'] for name, factors in inputs.items()}
    trace_dir = OUTPUT / 'trace_inputs'
    trace_dir.mkdir(exist_ok=True)
    replay_paths = {}
    effective_counts = {}
    for trace, info in traces.items():
        path = prepare_trace_input(trace, inputs[trace], trace_dir)
        replay_paths[trace] = str(path)
        writes, effective = effective_write_counts(path, sectors_per_page, logical_sectors - 1)
        assert (writes, effective['multipage_writes']) == (info['writes'], info['multi_page_writes']), trace
        effective_counts[trace] = effective

    stats = {'Workload_Intensity_Stats_Enabled': 'true'}
    full = reference['policy_options']['pacs-full']
    options = {
        'baseline': stats,
        'pacs-nowl': {**full, 'PACS_Use_Average_Program_Latency': 'true'},
        'pacs-full': full,
        'pacs-read-aware': {**full, 'PACS_Read_Parallelism_Weight': '1'},
    }
    manifest = {
        'factor': 1,
        'settings': {**reference['settings'], 'chips_per_channel': resources['Chip'], 'dies_per_chip': resources['Die'],
                     'planes_per_die': resources['Plane'], 'blocks_per_plane': blocks_per_plane,
                     'logical_sectors': logical_sectors},
        'policy_options': options,
        'template_sha256': {name: file_sha256(template / name) for name in ('MQSim', 'ssdconfig.xml', 'workload.xml')},
        'traces': traces, 'effective_write_counts': effective_counts, 'replay_trace_paths': replay_paths,
    }
    path = OUTPUT / 'experiment.json'
    previous = read_json(path) if path.is_file() else None
    if previous and 'replay_trace_paths' not in previous:
        assert previous == {key: value for key, value in manifest.items() if key != 'replay_trace_paths'}
    elif previous:
        assert previous == manifest, 'Experiment inputs changed'
    if previous != manifest:
        write_json(path, manifest)
    return template, manifest


def read_p999_from_samples(runner, sample, case):
    raw = sample.read_bytes()
    if sample.suffix == '.gz':
        raw = gzip.decompress(raw)
    read_latency = np.fromstring(raw.rstrip(b','), sep=',', dtype=np.uint64)
    assert read_latency.size == case['reads'], sample
    p99, p999 = runner.percentiles(read_latency, 990, 999)
    assert p99 == case['latency']['read_p99_latency_ms'], sample
    assert int(read_latency.sum()) / case['reads'] / 1e6 == case['latency']['average_read_latency_ms'], sample
    return p999


def read_report(runner, case, trace, artifact_root=OUTPUT):
    result = ET.parse(artifact_root / case['result_xml']).find('./SSDDevice')
    read = result.find('Workload_Intensity/Read_Performance')
    stats = {child.tag: int(child.text) if child.text.isdecimal() else float(child.text)
             for child in read if not len(child)}
    assert stats['NAND_Read_Requests'] == case['reads']
    assert stats['NAND_Read_Pages'] == stats['Dispatched_User_Reads']
    assert stats['NAND_Read_Pages'] >= stats['NAND_Read_Requests']
    assert 0 <= stats['Multipage_Read_Die_Collision_Percent'] <= 100
    assert 0 <= stats['Mean_Read_Queue_Program_Overlap_ns'] <= stats['Mean_Read_Queue_Wait_ns']
    channel_times = [int(channel.findtext('Busy_Time_ns')) for channel in read.findall('Channel')]
    duration = case['simulated_duration_ns']
    assert len(channel_times) == 4 and all(0 <= time <= duration for time in channel_times)
    stats['Channel_Busy_Time_ns'] = channel_times
    stats['Mean_Channel_Busy_Percent'] = 100 * sum(channel_times) / (duration * len(channel_times))
    sample = artifact_root / case['latency_samples'] / f'{trace}_latency_1.csv.gz'
    case['latency']['read_p999_latency_ms'] = read_p999_from_samples(runner, sample, case)
    case['read_performance'] = stats
    layout = result.find('PACS/Read_Parallelism')
    if layout is not None:
        case['predicted_read_cost'] = {
            'plans': int(layout.findtext('Selected_Read_Cost/Samples')),
            'reduced_plans_vs_cwdp': int(layout.findtext('Reduced_Cost_Plans')),
            'increased_plans_vs_cwdp': int(layout.findtext('Increased_Cost_Plans')),
            'mean_selected_ns': float(layout.findtext('Selected_Read_Cost/Mean_ns')),
            'mean_cwdp_ns': float(layout.findtext('CWDP_Read_Cost/Mean_ns')),
        }
    return case


def write_report(results, artifact_root=OUTPUT, factor=1):
    labels = ('Baseline', 'PACS-NoWL', 'PACS-Full', 'Read-aware PACS-Full')
    latency = (
        ('average_write_latency_ms', '平均写'), ('p99_write_latency_ms', '写 P99'),
        ('p999_write_latency_ms', '写 P99.9'), ('average_read_latency_ms', '平均读'),
        ('read_p99_latency_ms', '读 P99'), ('read_p999_latency_ms', '读 P99.9'),
    )
    doc = [
        '# 读并行性感知 PACS', '',
        f'{len(results)} 条完整 trace，{factor}× 回放。4 Channel × 2 Chip × 1 Die × 2 Plane，每 Plane 1,437 块，16 KiB TLC，关闭写缓存。',
        '各组使用同一 P/E 300 的 256-WL 时延表。PACS 的 β 为 1，搜索预算为 256。读感知组的 λ 为 1。', '',
    ]
    changes = []
    for trace, cases in results.items():
        full, aware = (cases[mode] for mode in ('pacs-full', 'pacs-read-aware'))
        percentages = [100 * (aware['latency'][key] / full['latency'][key] - 1) for key, _ in latency]
        collision = 'Multipage_Read_Die_Collision_Percent'
        difference = aware['read_performance'][collision] - full['read_performance'][collision]
        changes.append([f'`{trace}`', *(f'{percent:+.2f}%' for percent in percentages), f'{difference:+.4f}'])
    doc += ['## Read-aware PACS-Full 相对 PACS-Full', '', '延迟变化为负值时，Read-aware 的延迟更低。', '',
            *table(['Trace', *(title for _, title in latency), 'Die 冲突率变化（百分点）'], changes), '']
    for trace, cases in results.items():
        latency_rows, read_rows = [], []
        for mode, label in zip(MODES, labels):
            case = cases[mode]
            latency_rows.append([label, *(f"{case['latency'][key]:.4f}" for key, _ in latency),
                                 str(case['gc_executions'])])
            read = case['read_performance']
            read_rows.append([label, f"{read['Mean_Read_Queue_Wait_ns'] / 1000:.3f}",
                              f"{read['Mean_Read_Queue_Program_Overlap_ns'] / 1000:.3f}",
                              f"{read['Mean_Distinct_Dies_Per_Multipage_Read']:.4f}",
                              f"{read['Mean_Distinct_Channels_Per_Multipage_Read']:.4f}",
                              f"{read['Multipage_Read_Die_Collision_Percent']:.4f}%",
                              f"{read['Die_Utilization_Stddev_Percentage_Points']:.5f}",
                              f"{read['Die_Queue_Depth_Stddev']:.6f}",
                              f"{sum(read['Channel_Busy_Time_ns']) / 1e9:.4f}"])
        doc += [f'## {trace}', '', '主机请求延迟单位为 ms。', '',
                *table(['策略', *(title for _, title in latency), 'GC 次数'], latency_rows), '',
                *table(['策略', '读排队（µs）', '与 Program 重叠（µs）', '跨页读 Die 数', '跨页读 Channel 数',
                        '跨页读 Die 冲突率', 'Die 利用率标准差（百分点）', 'Die 队列深度标准差',
                        'Channel 总繁忙时间（s）'], read_rows), '']
    doc += ['读排队和 Program 重叠按 NAND 读页事务算平均值。Die 和 Channel 数按实际访问多个 NAND 页的主机读请求算平均值。',
            '逐 Channel 繁忙时间和每组原始指标保存在 `metrics.json`。']
    (artifact_root / 'comparison.md').write_text('\n'.join(doc) + '\n', encoding='utf-8')


def main():
    parser = argparse.ArgumentParser(description='Replay the full trace roster on the single-Die P/E 300 configuration.')
    parser.add_argument('--simulator', type=Path)
    parser.add_argument('--jobs', type=int, default=8)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    template, manifest = setup(args.simulator)
    runner = intensity.load_module('replay_read_parallelism', intensity.RELATED / 'run_experiment.py')
    runner.EXPERIMENT, runner.MODES = OUTPUT, MODES
    runner.verify_inputs(template)
    pilot = intensity.load_module('read_parallelism_wl_decisions', intensity.PILOT / 'run_experiment.py')
    traces = manifest['traces']
    total = len(traces) * len(MODES)
    with TemporaryDirectory(prefix='mqsim-read-policy-') as workdir:
        templates = {mode: intensity.device_template(workdir, mode, policy, manifest['policy_options'][mode], template)
                     for mode, policy in MODES.items()}

        def replay(trace, mode):
            original = traces[trace]
            replay_path = manifest['replay_trace_paths'][trace]
            case_dir = OUTPUT / 'run' / f'{trace}-{mode}'
            if (case_dir / 'metrics.json').is_file():
                actual = ET.parse(case_dir / 'workload.xml').findtext('.//File_Path')
                assert actual in (original['path'], replay_path), (trace, mode, actual)
                replay_path = actual
            details = {**original, 'path': replay_path}
            case = runner.run_case(templates[mode], 'MQSim', trace, mode, details)
            assert case['host_write_page_transactions'] == manifest['effective_write_counts'][trace]['write_pages']
            case = intensity.verify_case(case, runner, trace, 1, mode, details, None, pilot, manifest, OUTPUT, template)
            return read_report(runner, case, trace)

        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            order = sorted(traces, key=lambda name: -(traces[name]['reads'] + traces[name]['writes']))
            pending = {pool.submit(replay, trace, mode): (trace, mode) for trace in order for mode in MODES}
            cases, failures = {}, []
            for job in as_completed(pending):
                resource = pending[job]
                try:
                    cases[resource] = job.result()
                    print(f'[{len(cases)}/{total}] {resource[0]} {resource[1]} verified', flush=True)
                except Exception as error:
                    failures.append(resource)
                    print(f'FAILED {resource}: {error!r}', flush=True)
    if failures:
        raise SystemExit(f'{len(failures)} cases failed validation: {failures}')
    results = {trace: {mode: cases[trace, mode] for mode in MODES} for trace in traces}
    write_json(OUTPUT / 'metrics.json', {'trace_count': len(traces), 'run_count': total, 'per_trace': results})
    write_report(results)


if __name__ == '__main__':
    main()
