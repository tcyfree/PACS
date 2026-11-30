import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from os.path import relpath
from statistics import median
from tempfile import TemporaryDirectory

import run_compressed_nowl as nowl


single, intensity = nowl.single, nowl.intensity
REFERENCE, TEMPLATE = nowl.OUTPUT, nowl.TEMPLATE
OUTPUT = REFERENCE.with_name('mqsim-soml-read-pe300-invalid90-pacs-expanded')
TRACE_ARCHIVE = nowl.compressed.prefill.multifactor.OUTPUT
FACTORS = ('1', '5', '10', '50', '100', '1000')
MODES = {'pacs-full': 'PACS', 'pacs-nowl': 'PACS'}
LATENCY = nowl.LATENCY


def setup():
    reference = single.read_json(REFERENCE / 'experiment.json')
    controls = single.read_json(REFERENCE / 'metrics.json')
    archive = single.read_json(TRACE_ARCHIVE / 'experiment.json')
    assert reference['prefill']['target_percent'] == 90
    assert len(reference['traces']) == len(controls['per_trace']) == 16
    assert reference['traces'].keys() == controls['per_trace'].keys() == archive['traces'].keys()
    assert archive['effective_write_counts'] == reference['effective_write_counts']
    options = {mode: reference['policy_options'][mode] for mode in MODES}
    assert options['pacs-full'][nowl.AVERAGE] == 'false'
    assert options['pacs-nowl'] == {**options['pacs-full'], nowl.AVERAGE: 'true'}
    for name, digest in reference['template_sha256'].items():
        assert single.file_sha256(TEMPLATE / name) == digest, name

    traces = {}
    for trace, original in reference['traces'].items():
        versions = archive['traces'][trace]
        assert versions['1']['sha256'] == original['sha256'], trace
        traces[trace] = {}
        for factor in FACTORS[1:]:
            entry = versions[factor]
            path = TRACE_ARCHIVE / f'{factor}x' / 'sortedTrace' / f'{trace}.csv'
            assert entry['span_ns'] == original['span_ns'] * int(factor), (trace, factor)
            assert entry['last_timestamp_ns'] == original['first_timestamp_ns'] + entry['span_ns']
            for key in ('payload_sha256', 'reads', 'writes', 'multi_page_writes', 'bytes',
                        'first_timestamp_ns', 'zero_interval_pairs'):
                assert entry[key] == original[key], (trace, factor, key)
            assert single.file_sha256(path) == entry['sha256'], (trace, factor)
            traces[trace][factor] = {**entry, 'path': str(path)}

    manifest = {
        'factors': list(FACTORS), 'settings': reference['settings'], 'prefill': reference['prefill'],
        'policy_options': options, 'template_sha256': reference['template_sha256'],
        'timestamp_transform': 't0 + factor * (t - t0)',
        'traces': traces, 'effective_write_counts': reference['effective_write_counts'],
        'nowl_prediction_ns': reference['nowl_prediction_ns'],
        'reference_metrics_sha256': single.file_sha256(REFERENCE / 'metrics.json'),
    }
    OUTPUT.mkdir(exist_ok=True)
    path = OUTPUT / 'experiment.json'
    if path.is_file():
        assert single.read_json(path) == manifest, 'Experiment inputs changed'
    else:
        single.write_json(path, manifest)
    return manifest, controls


def replay_pair(runner, trace, factor, devices, pilot, manifest):
    timing = manifest['traces'][trace][factor]
    cases = {}
    for mode in MODES:
        case = runner.run_case(devices[mode], 'MQSim', trace, mode, timing)
        assert case['host_write_page_transactions'] == manifest['effective_write_counts'][trace]['write_pages']
        assert int(case['policy_counters']['Average_Program_Latency_ns']) == manifest['nowl_prediction_ns']
        case = intensity.verify_case(case, runner, trace, int(factor), mode, timing, None, pilot, manifest, OUTPUT, TEMPLATE)
        case = single.read_report(runner, case, trace, OUTPUT)
        cases[mode] = nowl.compressed.prefill.verify_prefill(case, manifest['prefill'], OUTPUT)
    inputs = [(OUTPUT / cases[mode]['result_xml']).parent for mode in ('pacs-nowl', 'pacs-full')]
    nowl.verify_config(*inputs)
    return cases


def summarize(cases, manifest, controls):
    per_trace = {trace: {'factors': {}} for trace in manifest['traces']}
    stats, relative_rows, absolute_rows, gc_rows = {}, [], [], []
    for factor in FACTORS:
        deltas, differences = {k: [] for k in LATENCY}, {k: [] for k in LATENCY}
        absolute = {mode: {k: [] for k in LATENCY} for mode in MODES}
        gc = {mode: {k: 0 for k in ('gc_executions', 'gc_moved_pages', 'nand_erases')} for mode in MODES}
        for trace, group in per_trace.items():
            if factor == '1':
                control = controls['per_trace'][trace]['factors'][factor]['policies']
                policies = {}
                for mode in MODES:
                    case = control[mode]
                    paths = {k: relpath(REFERENCE / case[k], OUTPUT) for k in ('result_xml', 'latency_samples', 'log')}
                    policies[mode] = {**case, **paths}
            else:
                policies = cases[trace, factor]
            before, after = (policies[mode]['latency'] for mode in ('pacs-nowl', 'pacs-full'))
            changes = {k: 100 * (after[k] / before[k] - 1) for k in LATENCY}
            group['factors'][factor] = {'policies': policies, 'pacs_vs_nowl_latency_percent': changes}
            for k in LATENCY:
                deltas[k].append(changes[k])
                differences[k].append(after[k] - before[k])
            for mode, case in policies.items():
                assert case['prefill'] == controls['prefill']
                assert case['requests_completed'] == policies['pacs-full']['requests_completed']
                for k in LATENCY:
                    absolute[mode][k].append(case['latency'][k])
                for k in gc[mode]:
                    gc[mode][k] += case[k]
        relative = {k: {'median': median(v), 'lower': sum(x < 0 for x in v), 'equal': sum(x == 0 for x in v),
                        'higher': sum(x > 0 for x in v)} for k, v in deltas.items()}
        abs_medians = {mode: {k: median(v) for k, v in values.items()} for mode, values in absolute.items()}
        stats[factor] = {'pacs_vs_nowl_latency_percent': relative, 'latency_median_ms': abs_medians, 'gc_totals': gc,
                         'pacs_minus_nowl_latency_median_ms': {k: median(v) for k, v in differences.items()}}
        relative_rows.append([f'{factor}×', *(f"{relative[k]['median']:+.2f}%" for k in LATENCY)])
        for mode in ('pacs-nowl', 'pacs-full'):
            absolute_rows.append([f'{factor}×', nowl.LABELS[mode], *(f'{abs_medians[mode][k]:.4f}' for k in LATENCY)])
            gc_rows.append([f'{factor}×', nowl.LABELS[mode], *(f'{v:,}' for v in gc[mode].values())])
    new_runs = len(cases) * len(MODES)
    reused = len(per_trace) * len(MODES)
    single.write_json(OUTPUT / 'metrics.json', {
        'new_replays': new_runs, 'reused_1x_replays': reused, 'trace_count': len(per_trace),
        'factors': list(FACTORS), 'prefill': controls['prefill'], 'nowl_prediction_ns': manifest['nowl_prediction_ns'],
        'summary_by_factor': stats, 'per_trace': per_trace,
    })
    table = single.table
    report = [
        '# 90% 物理无效页预填充下的到达间隔放大实验', '',
        f'{len(per_trace)} 条 trace，新增 {new_runs} 组，复用同配置的 {reused} 组 1× 对照。',
        '两组沿用 P/E 300、每 Chip 1 Die、16 KiB TLC 和关闭写缓存的设备配置。'
        '只有 PACS 的编程延迟预测方式不同，NAND 实际执行使用同一张逐 WL 延迟表。',
        '只放大相对首条请求的时间间隔，并核对归档的放大 trace 哈希。', '',
        '## PACS-Full 相对 PACS-NoWL', '',
        '先计算同一 trace 的百分比变化，再对 16 条 trace 取中位数。负值表示 PACS-Full 延迟更低。', '',
        *table(['倍率', *LATENCY.values()], relative_rows), '',
        '## NVMe 入队至完成的绝对延迟（ms）', '',
        '每项数值为对应策略在 16 条 trace 上的绝对延迟中位数。', '',
        *table(['倍率', '策略', *LATENCY.values()], absolute_rows, labels=2), '',
        '## GC 统计', '',
        *table(['倍率', '策略', 'GC 次数', 'GC 搬移页数', 'NAND 擦除次数'], gc_rows, labels=2), '',
        '逐 trace 指标及原始结果路径见 [metrics.json](metrics.json)。', '',
    ]
    (OUTPUT / 'comparison.md').write_text('\n'.join(report), encoding='utf-8')


def main():
    parser = argparse.ArgumentParser(description='Replay longer arrival intervals with 90% invalid physical pages.')
    parser.add_argument('--jobs', type=int, default=8)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    manifest, controls = setup()
    pilot = intensity.load_module('expanded_wl_decisions', intensity.PILOT / 'run_experiment.py')
    runners = {factor: intensity.load_module(f'expanded_{factor}', intensity.RELATED / 'run_experiment.py')
               for factor in FACTORS[1:]}
    for factor, runner in runners.items():
        runner.EXPERIMENT, runner.MODES = OUTPUT / f'{factor}x', MODES
        runner.verify_inputs(TEMPLATE)
    traces = manifest['traces']
    order = sorted(traces, key=lambda n: -(traces[n]['5']['reads'] + traces[n]['5']['writes']))
    cases, failures = {}, []
    with TemporaryDirectory(prefix='mqsim-expanded-devices-') as workdir:
        devices = {mode: intensity.device_template(workdir, mode, policy, manifest['policy_options'][mode], TEMPLATE)
                   for mode, policy in MODES.items()}
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            pending = {pool.submit(replay_pair, runner, trace, factor, devices, pilot, manifest): (trace, factor)
                       for trace in order for factor, runner in runners.items()}
            for job in as_completed(pending):
                trace, factor = pending[job]
                try:
                    cases[trace, factor] = job.result()
                    print(f'[{2 * len(cases)}/{2 * len(pending)}] {factor}x {trace} both policies verified', flush=True)
                except Exception as error:
                    failures.append((trace, factor))
                    print(f'FAILED {factor}x {trace}: {error!r}', flush=True)
    if failures:
        raise SystemExit(f'{len(failures)} trace/factor pairs failed validation: {failures}')
    summarize(cases, manifest, controls)


if __name__ == '__main__':
    main()
