import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from importlib.util import module_from_spec, spec_from_file_location
from os.path import relpath
from pathlib import Path
import shutil
from statistics import median
from tempfile import TemporaryDirectory
from xml.etree import ElementTree as ET


script = spec_from_file_location('single_die_read_parallelism', Path(__file__).with_name('run_experiment.py'))
single = module_from_spec(script)
script.loader.exec_module(single)

OUTPUT = single.OUTPUT.with_name(single.OUTPUT.name + '-seven-factors')
LATENCY = {
    'average_write_latency_ms': '平均写', 'p99_write_latency_ms': '写 P99', 'p999_write_latency_ms': '写 P99.9',
    'average_read_latency_ms': '平均读', 'read_p99_latency_ms': '读 P99', 'read_p999_latency_ms': '读 P99.9',
}
COLLISION = 'Multipage_Read_Die_Collision_Percent'
LEPA_COMPARISON = {'lepa': 'LEPA', 'pacs-full': 'PACS-Full', 'pacs-read-aware': 'Read-aware PACS-Full'}


def stage_trace(target, frozen, original, factor):
    if not target.is_file():
        target.parent.mkdir(parents=True, exist_ok=True)
        try:
            target.hardlink_to(frozen['path'])
        except FileNotFoundError:
            with TemporaryDirectory(prefix='.scale-', dir=target.parent) as workdir:
                staged = Path(workdir) / target.name
                origin = frozen['first_timestamp_ns']
                with original.open('rb') as source, staged.open('wb') as destination:
                    for line in source:
                        timestamp, space, payload = line.partition(b' ')
                        scaled = origin + factor * (int(timestamp) - origin)
                        destination.write(str(scaled).encode('ascii') + space + payload)
                assert single.file_sha256(staged) == frozen['sha256'], staged
                staged.replace(target)
    assert single.file_sha256(target) == frozen['sha256'], target


def setup(simulator):
    prior_manifest = single.read_json(single.OUTPUT / 'experiment.json')
    first = single.read_json(single.OUTPUT / 'metrics.json')
    reference = single.read_json(single.REFERENCE / 'experiment.json')
    trace_manifest = single.REFERENCE / reference['trace_manifest']
    assert single.file_sha256(trace_manifest) == reference['trace_manifest_sha256']
    roster = single.read_json(trace_manifest)
    factors = roster['factors']
    assert factors[0] == 1
    assert roster['traces'].keys() == prior_manifest['traces'].keys() == first['per_trace'].keys()
    assert first['run_count'] == len(roster['traces']) * len(single.MODES)

    template = OUTPUT / 'template'
    template.mkdir(parents=True, exist_ok=True)
    for filename, digest in prior_manifest['template_sha256'].items():
        if not (template / filename).is_file():
            shutil.copy2(single.OUTPUT / 'template' / filename, template / filename)
        assert single.file_sha256(template / filename) == digest, filename
    if simulator:
        assert single.file_sha256(simulator) == prior_manifest['template_sha256']['MQSim']
    assert ET.parse(template / 'ssdconfig.xml').findtext('.//Die_No_Per_Chip') == '1'
    assert ET.parse(template / 'workload.xml').findtext('.//Die_IDs') == '0'

    traces = {}
    for name, by_factor in roster['traces'].items():
        original = Path(prior_manifest['replay_trace_paths'][name])
        assert by_factor['1'] == prior_manifest['traces'][name]
        assert single.file_sha256(original) == by_factor['1']['sha256']
        traces[name] = {'1': {**by_factor['1'], 'path': str(original)}}
        for factor in factors[1:]:
            entry = by_factor[str(factor)]
            assert entry['payload_sha256'] == by_factor['1']['payload_sha256']
            assert entry['span_ns'] == by_factor['1']['span_ns'] * factor
            target = OUTPUT / f'{factor}x' / 'sortedTrace' / f'{name}.csv'
            stage_trace(target, entry, original, factor)
            traces[name][str(factor)] = {**entry, 'path': str(target)}
    manifest = {
        'factors': factors, 'settings': prior_manifest['settings'],
        'policy_options': prior_manifest['policy_options'], 'template_sha256': prior_manifest['template_sha256'],
        'traces': traces, 'effective_write_counts': prior_manifest['effective_write_counts'],
        'reused_1x_manifest_sha256': single.file_sha256(single.OUTPUT / 'experiment.json'),
        'reused_1x_metrics_sha256': single.file_sha256(single.OUTPUT / 'metrics.json'),
    }
    path = OUTPUT / 'experiment.json'
    if path.is_file():
        assert single.read_json(path) == manifest, 'Experiment inputs changed'
    else:
        single.write_json(path, manifest)
    return template, manifest, first['per_trace']


def percent_change(before, after):
    return 100 * (after / before - 1)


def extract_lepa_reference(manifest):
    source = single.REFERENCE
    experiment = single.read_json(source / 'experiment.json')
    archived = single.read_json(source / 'metrics.json')
    trace_manifest = source / experiment['trace_manifest']
    assert single.file_sha256(trace_manifest) == experiment['trace_manifest_sha256']
    roster = single.read_json(trace_manifest)['traces']
    assert archived['factors'] == manifest['factors']
    assert roster.keys() == archived['per_trace'].keys() == manifest['traces'].keys()
    for filename in ('ssdconfig.xml', 'workload.xml'):
        assert experiment['template_sha256'][filename] == manifest['template_sha256'][filename]
    template = ET.parse(source / 'template/ssdconfig.xml')
    geometry = ('Flash_Channel_Count', 'Chip_No_Per_Channel', 'Die_No_Per_Chip', 'Plane_No_Per_Die',
                'Block_No_Per_Plane', 'Page_Capacity', 'Wordline_Program_Latencies')
    runner = single.intensity.load_module('lepa_sample_percentiles', single.intensity.RELATED / 'run_experiment.py')
    references = {}
    for trace, by_factor in manifest['traces'].items():
        references[trace] = {}
        for factor, details in by_factor.items():
            frozen = roster[trace][factor]
            assert details['sha256'] == frozen['sha256'], (trace, factor)
            case = archived['per_trace'][trace]['factors'][factor]['policies']['lepa']
            assert (case['reads'], case['writes']) == (details['reads'], details['writes']), (trace, factor)
            case_dir = (source / case['result_xml']).parent
            device = ET.parse(case_dir / 'ssdconfig.xml')
            assert all(device.findtext('.//' + tag) == template.findtext('.//' + tag) for tag in geometry)
            assert device.findtext('.//LEPA_Enabled') == 'true' and device.findtext('.//LEPA_WL_Aware_Enabled') == 'false'
            workload = ET.parse(case_dir / 'workload.xml')
            assert workload.findtext('.//Die_IDs') == '0'
            assert workload.findtext('.//Device_Level_Data_Caching_Mode') == 'TURNED_OFF'
            assert Path(workload.findtext('.//File_Path')).resolve() == Path(frozen['path']).resolve()
            sample = source / case['latency_samples'] / f'{trace}_latency_1.csv'
            if not sample.is_file():
                sample = sample.with_suffix('.csv.gz')
            latency = {key: case['latency'][key] for key in LATENCY if key != 'read_p999_latency_ms'}
            latency['read_p999_latency_ms'] = single.read_p999_from_samples(runner, sample, case)
            references[trace][factor] = {'latency_ms': latency, 'read_samples': relpath(sample, OUTPUT)}
    return references


def summarize(results, manifest):
    lepa = extract_lepa_reference(manifest)
    report = {name: {'factors': {}} for name in manifest['traces']}
    rows, stats_by_factor = [], {}
    read_p999_rows, read_p999_by_factor = [], {}
    lepa_rows, lepa_medians = [], {}
    one_link = relpath(single.OUTPUT / 'comparison.md', OUTPUT)
    for factor in manifest['factors']:
        by_trace = results[factor]
        changes = {key: [] for key in (*LATENCY, COLLISION)}
        for trace, cases in by_trace.items():
            before, after = (cases[mode] for mode in ('pacs-full', 'pacs-read-aware'))
            deltas = {key: percent_change(before['latency'][key], after['latency'][key]) for key in LATENCY}
            collision = after['read_performance'][COLLISION] - before['read_performance'][COLLISION]
            reference = lepa[trace][str(factor)]
            lepa_latency = reference['latency_ms']
            paired = {'lepa': lepa_latency, 'pacs-full': before['latency'], 'pacs-read-aware': after['latency']}
            assert all((case['reads'], case['writes']) == (manifest['traces'][trace][str(factor)]['reads'],
                                                         manifest['traces'][trace][str(factor)]['writes'])
                       for case in (before, after))
            versus_lepa = {mode: {key: percent_change(lepa_latency[key], latency[key]) for key in LATENCY}
                           for mode, latency in paired.items()}
            paths = {}
            for mode, case in cases.items():
                root = single.OUTPUT if factor == 1 else OUTPUT / f'{factor}x'
                paths[mode] = {**case, **{key: relpath(root / case[key], OUTPUT)
                                        for key in ('result_xml', 'log', 'latency_samples')}}
            report[trace]['factors'][str(factor)] = {
                'policies': paths, 'read_aware_vs_full_latency_percent': deltas, 'die_collision_difference_pp': collision,
                'lepa_reference': reference, 'latency_vs_lepa_percent': versus_lepa,
            }
            for key, delta in {**deltas, COLLISION: collision}.items():
                changes[key].append(delta)
        stats = {key: {'median': median(values), 'lower': sum(value < 0 for value in values),
                       'equal': sum(value == 0 for value in values), 'higher': sum(value > 0 for value in values)}
                 for key, values in changes.items()}
        stats_by_factor[str(factor)] = stats
        link = one_link if factor == 1 else f'{factor}x/comparison.md'
        read_p999 = {mode: median(case[mode]['latency']['read_p999_latency_ms'] for case in by_trace.values())
                     for mode in single.MODES}
        read_p999['lepa'] = median(lepa[trace][str(factor)]['latency_ms']['read_p999_latency_ms'] for trace in by_trace)
        read_p999_by_factor[str(factor)] = read_p999
        read_p999_rows.append([f'[{factor}×]({link})',
                               *(f'{read_p999[mode]:.4f}' for mode in ('baseline', 'lepa', 'pacs-nowl', 'pacs-full',
                                                                      'pacs-read-aware'))])
        medians = {mode: {key: median(report[trace]['factors'][str(factor)]['latency_vs_lepa_percent'][mode][key]
                                       for trace in by_trace) for key in LATENCY} for mode in LEPA_COMPARISON}
        lepa_medians[str(factor)] = medians
        best = {key: min(row[key] for row in medians.values()) for key in LATENCY}
        for mode, label in LEPA_COMPARISON.items():
            cells = []
            for key, value in medians[mode].items():
                cell = f'{value:+.2f}%' if value else '0.00%'
                cells.append(f'**{cell}**' if value == best[key] else cell)
            lepa_rows.append([f'{factor}×', label, *cells])
        rows.append([f'[{factor}×]({link})', *(f"{stats[key]['median']:+.2f}%" for key in LATENCY),
                     f"{stats['read_p999_latency_ms']['lower']}/16", f"{stats[COLLISION]['median']:+.4f}"])
    data = {
        'trace_count': len(report), 'run_count': len(report) * len(single.MODES) * len(results),
        'reused_1x_count': len(report) * len(single.MODES), 'factors': manifest['factors'],
        'read_p999_median_ms': read_p999_by_factor, 'median_changes': stats_by_factor, 'per_trace': report,
        'reused_lepa_count': sum(len(factors) for factors in lepa.values()),
        'lepa_source_metrics': relpath(single.REFERENCE / 'metrics.json', OUTPUT),
        'median_changes_vs_lepa_percent': lepa_medians,
    }
    single.write_json(OUTPUT / 'metrics.json', data)
    lepa_traces = [[f'`{name}`', *(f"{samples[str(f)]['latency_ms']['read_p999_latency_ms']:.6f}"
                                 for f in manifest['factors'])] for name, samples in lepa.items()]
    doc = [
        '# 单 Die 读并行性倍率实验', '',
        '16 条 trace，七个倍率。使用 P/E 300 的 256-WL 时延表、16 KiB TLC 和每 Chip 1 个 Die，关闭写缓存。',
        'LEPA 复用此前同配置的 112 组结果，读 P99.9 从原始读延迟样本提取。原报告中的 Baseline 对应 CWDP 静态映射。', '',
        '## 以 LEPA 为基准的延迟变化', '',
        '对同一 trace、同一倍率计算 `100 × (策略延迟 / LEPA 延迟 − 1)`，再取 16 条 trace 的中位数。',
        '每个倍率内，各指标的最低值加粗。', '',
        *single.table(['请求间隔倍率', '策略', *LATENCY.values()], lepa_rows, labels=2), '',
        '## 读 P99.9 绝对值（ms）', '',
        '每格先按 trace 计算读 P99.9，再对 16 条 trace 的结果取中位数。', '',
        *single.table(['倍率', 'CWDP（静态）', 'LEPA', 'PACS-NoWL', 'PACS-Full', 'Read-aware PACS-Full'], read_p999_rows), '',
        '## Read-aware PACS-Full 相对 PACS-Full', '',
        '下表为 Read-aware PACS-Full（λ=1）相对 PACS-Full 的逐 trace 变化中位数。', '',
        *single.table(['倍率', *LATENCY.values(), '读 P99.9 下降条数', 'Die 冲突率差（百分点）'], rows), '',
        '## LEPA 逐 trace 读 P99.9（ms）', '',
        *single.table(['Trace', *(f'{factor}×' for factor in manifest['factors'])], lepa_traces), '',
    ]
    (OUTPUT / 'comparison.md').write_text('\n'.join(doc), encoding='utf-8')


def main():
    parser = argparse.ArgumentParser(description='Replay all seven P/E 300 interval factors on the single-Die configuration.')
    parser.add_argument('--simulator', type=Path)
    parser.add_argument('--jobs', type=int, default=16)
    parser.add_argument('--report-only', action='store_true', help='Regenerate comparisons from archived results.')
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    if args.report_only:
        manifest = single.read_json(OUTPUT / 'experiment.json')
        results = {}
        for factor in manifest['factors']:
            folder = single.OUTPUT if factor == 1 else OUTPUT / f'{factor}x'
            data = single.read_json(folder / 'metrics.json')
            assert data['run_count'] == len(manifest['traces']) * len(single.MODES)
            assert data['per_trace'].keys() == manifest['traces'].keys()
            results[factor] = data['per_trace']
        summarize(results, manifest)
        return
    template, manifest, first = setup(args.simulator)
    intensity = single.intensity
    pilot = intensity.load_module('multifactor_wl_decisions', intensity.PILOT / 'run_experiment.py')
    factors = manifest['factors'][1:]
    runners = {factor: intensity.load_module(f'replay_{factor}x', intensity.RELATED / 'run_experiment.py')
               for factor in factors}
    for factor, runner in runners.items():
        runner.EXPERIMENT, runner.MODES = OUTPUT / f'{factor}x', single.MODES
        runner.verify_inputs(template)
    traces = manifest['traces']
    order = sorted(traces, key=lambda name: -(traces[name]['1']['reads'] + traces[name]['1']['writes']))
    case_count = len(traces) * len(single.MODES)
    total = case_count * len(factors)
    with TemporaryDirectory(prefix='mqsim-read-multifactor-') as workdir:
        templates = {mode: intensity.device_template(workdir, mode, policy, manifest['policy_options'][mode], template)
                     for mode, policy in single.MODES.items()}

        def replay(factor, trace, mode):
            runner = runners[factor]
            details = traces[trace][str(factor)]
            case = runner.run_case(templates[mode], 'MQSim', trace, mode, details)
            assert case['host_write_page_transactions'] == manifest['effective_write_counts'][trace]['write_pages']
            case = intensity.verify_case(case, runner, trace, factor, mode, details, None, pilot, manifest,
                                         runner.EXPERIMENT, template)
            return single.read_report(runner, case, trace, runner.EXPERIMENT)

        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            pending = {pool.submit(replay, factor, trace, mode): (factor, trace, mode)
                       for factor in factors for trace in order for mode in single.MODES}
            cases, failures = {factor: {} for factor in factors}, []
            results = {1: first}
            verified = 0
            for job in as_completed(pending):
                factor, trace, mode = pending[job]
                try:
                    cases[factor][trace, mode] = job.result()
                except Exception as error:
                    failures.append((factor, trace, mode))
                    print(f'FAILED {factor}x {trace} {mode}: {error!r}', flush=True)
                    continue
                verified += 1
                print(f'[{verified}/{total}] {factor}x {trace} {mode} verified', flush=True)
                if len(cases[factor]) == case_count:
                    by_trace = {name: {key: cases[factor][name, key] for key in single.MODES} for name in traces}
                    results[factor] = by_trace
                    folder = runners[factor].EXPERIMENT
                    single.write_json(folder / 'metrics.json', {'factor': factor, 'run_count': case_count, 'per_trace': by_trace})
                    single.write_report(by_trace, folder, factor)
    if failures:
        raise SystemExit(f'{len(failures)} cases failed validation: {failures}')
    assert verified == total
    summarize(results, manifest)


if __name__ == '__main__':
    main()
