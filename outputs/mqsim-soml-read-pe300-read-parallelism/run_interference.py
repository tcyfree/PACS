import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from importlib.util import module_from_spec, spec_from_file_location
from os.path import relpath
from pathlib import Path
import shutil
from statistics import median
from tempfile import TemporaryDirectory
from xml.etree import ElementTree as ET


spec = spec_from_file_location('read_parallelism_factors', Path(__file__).with_name('run_all_factors.py'))
multifactor = module_from_spec(spec)
spec.loader.exec_module(multifactor)
single = multifactor.single
intensity = single.intensity
CONTROL = multifactor.OUTPUT
OUTPUT = CONTROL.with_name('mqsim-soml-read-pe300-read-write-interference-single-die-seven-factors')
MODE = 'pacs-interference-aware'
WEIGHT = 'PACS_Read_Write_Interference_Weight'
LABELS = {**multifactor.LEPA_COMPARISON, MODE: 'Interference-aware PACS-Full'}
OVERLAP = 'Mean_Read_Queue_Program_Overlap_ns'
COLLISION = multifactor.COLLISION


def setup(simulator):
    prior = single.read_json(CONTROL / 'experiment.json')
    metrics = single.read_json(CONTROL / 'metrics.json')
    assert metrics['per_trace'].keys() == prior['traces'].keys()
    assert metrics['factors'] == prior['factors']
    assert metrics['reused_lepa_count'] == len(prior['traces']) * len(prior['factors'])
    options = {**prior['policy_options']['pacs-read-aware'], WEIGHT: '1'}
    template = OUTPUT / 'template'
    template.mkdir(parents=True, exist_ok=True)
    for filename in ('ssdconfig.xml', 'workload.xml'):
        if not (template / filename).is_file():
            shutil.copy2(CONTROL / 'template' / filename, template / filename)
        assert single.file_sha256(template / filename) == prior['template_sha256'][filename]
    binary = template / 'MQSim'
    if not binary.is_file():
        shutil.copy2(simulator or OUTPUT.parents[1] / 'MQSim', binary)
    binary_hash = single.file_sha256(binary)
    if simulator:
        assert single.file_sha256(simulator) == binary_hash, 'Simulator differs from the recorded binary'

    traces = {}
    for name, by_factor in prior['traces'].items():
        traces[name] = {}
        for factor, entry in by_factor.items():
            target = OUTPUT / f'{factor}x' / 'sortedTrace' / f'{name}.csv'
            multifactor.stage_trace(target, entry, Path(by_factor['1']['path']), int(factor))
            traces[name][factor] = {**entry, 'path': str(target)}
    manifest = {
        'factors': prior['factors'], 'settings': prior['settings'], 'policy_options': {MODE: options},
        'template_sha256': {**prior['template_sha256'], 'MQSim': binary_hash},
        'control_metrics_sha256': single.file_sha256(CONTROL / 'metrics.json'),
        'traces': traces, 'effective_write_counts': prior['effective_write_counts'],
    }
    path = OUTPUT / 'experiment.json'
    if path.is_file():
        assert single.read_json(path) == manifest, 'Experiment inputs changed'
    else:
        single.write_json(path, manifest)
    return template, manifest, metrics['per_trace']


def read_interference_stats(folder, case):
    node = ET.parse(folder / case['result_xml']).find('./SSDDevice/PACS/Read_Write_Interference')
    stats = {name: int(node.findtext(name)) for name in ('Read_Activity_Decay_ns', 'Observed_Host_Read_Pages',
                                                       'Reduced_Cost_Plans', 'Increased_Cost_Plans')}
    stats['Weight'] = float(node.findtext('Weight'))
    assert stats['Weight'] == 1 and stats['Read_Activity_Decay_ns'] == 10_000_000
    assert stats['Observed_Host_Read_Pages'] == case['read_performance']['NAND_Read_Pages']
    plans = int(node.findtext('Selected_Read_Wait/Samples'))
    assert 0 < plans <= case['writes'] and plans == int(node.findtext('CWDP_Read_Wait/Samples'))
    assert 0 <= stats['Reduced_Cost_Plans'] + stats['Increased_Cost_Plans'] <= plans
    return {**stats, 'Scored_Plans': plans, 'Mean_CWDP_Read_Wait_ns': float(node.findtext('CWDP_Read_Wait/Mean_ns')),
            'Mean_Selected_Read_Wait_ns': float(node.findtext('Selected_Read_Wait/Mean_ns'))}


def summarize(cases, controls, manifest):
    latency_keys = multifactor.LATENCY
    report = {trace: {'factors': {}} for trace in controls}
    summaries, effect_rows, lepa_rows = {}, [], []
    for factor in manifest['factors']:
        effects = {key: [] for key in (*latency_keys, OVERLAP, COLLISION)}
        normalized = {mode: {key: [] for key in latency_keys} for mode in LABELS}
        for trace in controls:
            old = controls[trace]['factors'][str(factor)]
            candidate = cases[factor, trace]
            before = old['policies']['pacs-read-aware']
            assert candidate['requests_completed'] == before['requests_completed']
            assert candidate['reads'] == before['reads'] and candidate['writes'] == before['writes']
            delta = {key: multifactor.percent_change(before['latency'][key], candidate['latency'][key])
                     for key in latency_keys}
            for key in (OVERLAP, COLLISION):
                delta[key] = candidate['read_performance'][key] - before['read_performance'][key]
            for key, value in delta.items():
                effects[key].append(value)
            lepa = old['lepa_reference']['latency_ms']
            versus_lepa = dict(old['latency_vs_lepa_percent'])
            versus_lepa[MODE] = {key: multifactor.percent_change(lepa[key], candidate['latency'][key])
                                 for key in latency_keys}
            for mode, values in versus_lepa.items():
                for key, value in values.items():
                    normalized[mode][key].append(value)
            folder = OUTPUT / f'{factor}x'
            paths = {key: relpath(folder / candidate[key], OUTPUT) for key in ('result_xml', 'log', 'latency_samples')}
            report[trace]['factors'][str(factor)] = {
                'interference_aware': {**candidate, **paths},
                'read_aware_latency_ms': before['latency'],
                'lepa_latency_ms': lepa,
                'change_vs_read_aware': delta,
                'latency_vs_lepa_percent': versus_lepa,
            }
        medians = {key: {'median': median(values), 'lower': sum(value < 0 for value in values),
                         'equal': sum(value == 0 for value in values), 'higher': sum(value > 0 for value in values)}
                   for key, values in effects.items()}
        lepa_medians = {mode: {key: median(values) for key, values in metrics.items()}
                        for mode, metrics in normalized.items()}
        summaries[str(factor)] = {'change_vs_read_aware': medians, 'latency_vs_lepa_percent': lepa_medians}
        effect_rows.append([f'{factor}×', *(f"{medians[key]['median']:+.2f}%" for key in latency_keys),
                            f"{medians['read_p999_latency_ms']['lower']}/{len(controls)}",
                            f"{medians[OVERLAP]['median'] / 1000:+.3f}", f"{medians[COLLISION]['median']:+.4f}"])
        best = {key: min(row[key] for row in lepa_medians.values()) for key in latency_keys}
        for mode, label in LABELS.items():
            cells = []
            for key, value in lepa_medians[mode].items():
                cell = f'{value:+.2f}%' if value else '0.00%'
                cells.append(f'**{cell}**' if value == best[key] else cell)
            lepa_rows.append([f'{factor}×', label, *cells])

    single.write_json(OUTPUT / 'metrics.json', {
        'new_replays': len(cases), 'trace_count': len(controls), 'factors': manifest['factors'],
        'control_metrics': relpath(CONTROL / 'metrics.json', OUTPUT),
        'summary_by_factor': summaries, 'per_trace': report,
    })
    doc = [
        '# PACS-Full 读写干扰实验', '',
        f'{len(controls)} 条 trace，七个倍率，补跑 {len(cases)} 个 Interference-aware PACS-Full 组合。',
        '使用单 Die、16 KiB TLC、P/E 300 的 256-WL 时延表并关闭写缓存。',
        '读并行性权重和读写干扰权重均为 1，读活动衰减时间为 10 ms。对照结果来自同配置的既有实验。', '',
        '## 相对 Read-aware PACS-Full', '',
        '延迟列按同一 trace 和倍率计算百分比后取中位数。Program 重叠和 Die 冲突率列为逐 trace 差值的中位数。', '',
        *single.table(['倍率', *latency_keys.values(), '读 P99.9 下降条数', 'Program 重叠差（µs）',
                       'Die 冲突率差（百分点）'], effect_rows), '',
        '## 以 LEPA 为基准', '',
        '先按同一 trace、同一倍率计算相对 LEPA 的延迟变化，再取中位数。每个倍率各指标的最低值加粗。', '',
        *single.table(['倍率', '策略', *latency_keys.values()], lepa_rows, labels=2), '',
        '逐 trace 的绝对延迟、诊断统计和对照数据保存在 [metrics.json](metrics.json)。', '',
    ]
    (OUTPUT / 'comparison.md').write_text('\n'.join(doc), encoding='utf-8')


def main():
    parser = argparse.ArgumentParser(description='Replay the interference-aware variant on the seven single-Die factors.')
    parser.add_argument('--simulator', type=Path)
    parser.add_argument('--jobs', type=int, default=16)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    template, manifest, controls = setup(args.simulator)
    runners = {factor: intensity.load_module(f'rw_replay_{factor}', intensity.RELATED / 'run_experiment.py')
               for factor in manifest['factors']}
    for factor, runner in runners.items():
        runner.EXPERIMENT, runner.MODES = OUTPUT / f'{factor}x', {MODE: 'PACS'}
        runner.verify_inputs(template)
    traces = manifest['traces']
    order = sorted(traces, key=lambda name: -(traces[name]['1']['reads'] + traces[name]['1']['writes']))
    with TemporaryDirectory(prefix='mqsim-rw-policy-') as workdir:
        device = intensity.device_template(workdir, MODE, 'PACS', manifest['policy_options'][MODE], template)

        def replay(factor, trace):
            runner = runners[factor]
            details = traces[trace][str(factor)]
            case = runner.run_case(device, 'MQSim', trace, MODE, details)
            assert case['host_write_page_transactions'] == manifest['effective_write_counts'][trace]['write_pages']
            case = intensity.verify_case(case, runner, trace, factor, MODE, details, None, None, manifest,
                                         runner.EXPERIMENT, template)
            case = single.read_report(runner, case, trace, runner.EXPERIMENT)
            assert case['policy_counters']['Program_Latency_Source'] == 'CONFIGURED'
            case['program_read_interference'] = read_interference_stats(runner.EXPERIMENT, case)
            return case

        cases, failures = {}, []
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            pending = {pool.submit(replay, factor, trace): (factor, trace)
                       for factor in manifest['factors'] for trace in order}
            for job in as_completed(pending):
                factor, trace = pending[job]
                try:
                    cases[factor, trace] = job.result()
                    print(f'[{len(cases)}/{len(pending)}] {factor}x {trace} verified', flush=True)
                except Exception as error:
                    failures.append((factor, trace))
                    print(f'FAILED {factor}x {trace}: {error!r}', flush=True)
    if failures:
        raise SystemExit(f'{len(failures)} replays failed validation: {failures}')
    summarize(cases, controls, manifest)


if __name__ == '__main__':
    main()
