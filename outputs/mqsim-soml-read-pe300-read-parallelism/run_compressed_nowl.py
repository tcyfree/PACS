import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from os.path import relpath
from pathlib import Path
from statistics import median
from tempfile import TemporaryDirectory
from xml.etree import ElementTree as ET

import run_compressed_prefill as compressed


REFERENCE = compressed.OUTPUT
OUTPUT = REFERENCE.with_name(REFERENCE.name + '-nowl')
TEMPLATE = REFERENCE / 'template'
MODE = 'pacs-nowl'
AVERAGE = 'PACS_Use_Average_Program_Latency'
FACTORS = ('1', *compressed.DENOMINATORS)
LATENCY = compressed.LATENCY
LABELS = {**compressed.LABELS, MODE: 'PACS-NoWL'}
single = compressed.single
intensity = compressed.intensity


def setup():
    reference = single.read_json(REFERENCE / 'experiment.json')
    controls = single.read_json(REFERENCE / 'metrics.json')
    assert controls['factors'] == list(FACTORS)
    assert controls['per_trace'].keys() == reference['traces'].keys()
    assert len(reference['traces']) == 16
    assert controls['new_replays'] + controls['reused_1x_replays'] == len(FACTORS) * 16 * 2
    assert reference['denominators'] == compressed.DENOMINATORS
    for name, expected in reference['template_sha256'].items():
        assert single.file_sha256(TEMPLATE / name) == expected, name
    for trace, original in reference['traces'].items():
        path = REFERENCE / 'sortedTrace' / f'{trace}.csv'
        assert single.file_sha256(path) == original['sha256'], trace
        original['path'] = str(path)
    full = reference['policy_options']['pacs-full']
    assert full[AVERAGE] == 'false'
    cfg = ET.parse(TEMPLATE / 'ssdconfig.xml')
    wl_table = list(map(int, cfg.findtext('.//Wordline_Program_Latencies').split()))
    assert len(wl_table) == 256 and len(set(wl_table)) > 1
    manifest = {
        **reference,
        'factors': list(FACTORS),
        'policy_options': {**reference['policy_options'], MODE: {**full, AVERAGE: 'true'}},
        'nowl_prediction_ns': sum(wl_table) // len(wl_table),
        'reused_metrics_sha256': single.file_sha256(REFERENCE / 'metrics.json'),
    }
    OUTPUT.mkdir(exist_ok=True)
    path = OUTPUT / 'experiment.json'
    if path.is_file():
        assert single.read_json(path) == manifest, 'Experiment inputs changed'
    else:
        single.write_json(path, manifest)
    return manifest, controls


def verify_config(new, full):
    actual, control = [ET.parse(p / 'ssdconfig.xml').getroot() for p in (new, full)]
    mode = actual.find('.//' + AVERAGE)
    assert mode.text == 'true' and control.findtext('.//' + AVERAGE) == 'false'
    mode.text = 'false'
    assert ET.tostring(actual) == ET.tostring(control), (new, 'Unexpected SSD configuration difference')
    actual, control = [ET.parse(p / 'workload.xml').getroot() for p in (new, full)]
    actual.find('.//File_Path').text = control.findtext('.//File_Path')
    assert ET.tostring(actual) == ET.tostring(control), (new, 'Unexpected workload configuration difference')


def replay(runner, trace, factor, device, pilot, manifest, control):
    folder = runner.EXPERIMENT
    run = folder / 'run' / f'{trace}-{MODE}'
    original = manifest['traces'][trace]
    full = control['policies']['pacs-full']
    full_path = REFERENCE / full['result_xml']
    assert full['policy_counters']['Program_Latency_Source'] == 'CONFIGURED'
    assert int(full['policy_counters']['Average_Program_Latency_ns']) == manifest['nowl_prediction_ns']
    with TemporaryDirectory(prefix='mqsim-nowl-trace-') as workdir:
        if (run / 'metrics.json').is_file():
            path = ET.parse(run / 'workload.xml').findtext('.//File_Path')
        elif factor == '1':
            path = original['path']
        else:
            target = Path(workdir) / f'{trace}.csv'
            scaled = compressed.compress_trace(original, manifest['denominators'][factor], target)
            assert scaled == control['compressed_trace'], (trace, factor, 'Compressed input mismatch')
            path = str(target)
        timing = {**original, **control.get('compressed_trace', {}), 'path': path}
        case = runner.run_case(device, 'MQSim', trace, MODE, timing)
    verify_config(run, full_path.parent)
    assert case['host_write_page_transactions'] == manifest['effective_write_counts'][trace]['write_pages']
    assert int(case['policy_counters']['Average_Program_Latency_ns']) == manifest['nowl_prediction_ns']
    case = intensity.verify_case(case, runner, trace, float(factor), MODE, timing, None, pilot, manifest, OUTPUT, TEMPLATE)
    case = single.read_report(runner, case, trace, OUTPUT)
    return compressed.prefill.verify_prefill(case, manifest['prefill'], OUTPUT)


def summarize(cases, manifest, controls):
    per_trace = {trace: {'factors': {}} for trace in manifest['traces']}
    summaries, relative_rows = {}, {mode: [] for mode in (MODE, 'lepa')}
    paired_ms_rows, absolute_rows, gc_rows = [], [], []
    for factor in FACTORS:
        changes = {mode: {k: [] for k in LATENCY} for mode in relative_rows}
        absolute = {mode: {k: [] for k in LATENCY} for mode in LABELS}
        paired_ms = {k: [] for k in LATENCY}
        gc = {mode: {k: 0 for k in ('gc_executions', 'gc_moved_pages', 'nand_erases')} for mode in LABELS}
        for trace, result in per_trace.items():
            control = controls['per_trace'][trace]['factors'][factor]
            policies = {MODE: cases[trace, factor]}
            for mode, case in control['policies'].items():
                paths = {key: relpath(REFERENCE / case[key], OUTPUT) for key in ('result_xml', 'latency_samples', 'log')}
                policies[mode] = {**case, **paths}
            deltas = {}
            for mode, values in changes.items():
                deltas[mode] = {k: compressed.prefill.multifactor.percent_change(
                    policies[mode]['latency'][k], policies['pacs-full']['latency'][k]) for k in LATENCY}
                for key, delta in deltas[mode].items():
                    values[key].append(delta)
            for mode, case in policies.items():
                assert case['prefill'] == controls['prefill']
                assert case['requests_completed'] == policies['pacs-full']['requests_completed']
                for k in LATENCY:
                    absolute[mode][k].append(case['latency'][k])
                for k in gc[mode]:
                    gc[mode][k] += case[k]
            for k in LATENCY:
                paired_ms[k].append(policies['pacs-full']['latency'][k] - policies[MODE]['latency'][k])
            result['factors'][factor] = {
                **control, 'policies': policies, 'pacs_vs_nowl_latency_percent': deltas[MODE],
            }
        summary = {}
        for mode, values in changes.items():
            delta = {k: {'median': median(v), 'lower': sum(x < 0 for x in v),
                         'equal': sum(x == 0 for x in v), 'higher': sum(x > 0 for x in v)} for k, v in values.items()}
            summary[f'pacs_vs_{mode.removeprefix("pacs-")}_latency_percent'] = delta
            relative_rows[mode].append([f'{factor}×', *(f"{delta[k]['median']:+.2f}%" for k in LATENCY)])
        absolute_medians = {mode: {k: median(v) for k, v in values.items()} for mode, values in absolute.items()}
        paired_ms_medians = {k: median(v) for k, v in paired_ms.items()}
        summaries[factor] = {**summary, 'pacs_minus_nowl_latency_median_ms': paired_ms_medians,
                             'latency_median_ms': absolute_medians, 'gc_totals': gc}
        paired_ms_rows.append([f'{factor}×', *(f'{v:+.4f}' for v in paired_ms_medians.values())])
        assert summary['pacs_vs_lepa_latency_percent'] == controls['summary_by_factor'][factor]['pacs_vs_lepa_latency_percent']
        for mode in LABELS:
            absolute_rows.append([f'{factor}×', LABELS[mode], *(f'{absolute_medians[mode][k]:.4f}' for k in LATENCY)])
            gc_rows.append([f'{factor}×', LABELS[mode], *(f'{v:,}' for v in gc[mode].values())])
    reused = controls['new_replays'] + controls['reused_1x_replays']
    single.write_json(OUTPUT / 'metrics.json', {
        'new_replays': len(cases), 'reused_replays': reused, 'trace_count': len(per_trace),
        'factors': list(FACTORS), 'prefill': controls['prefill'], 'nowl_prediction_ns': manifest['nowl_prediction_ns'],
        'summary_by_factor': summaries, 'per_trace': per_trace,
    })
    table = single.table
    report = [
        '# 90% 物理无效页预填充下的 WL 感知消融', '',
        f'{len(per_trace)} 条 trace，六个到达间隔倍率。新增 {len(cases)} 组 PACS-NoWL，复用 {reused} 组 LEPA 与 PACS-Full。',
        f"PACS-NoWL 的选址预测使用 {manifest['nowl_prediction_ns'] / 1000:.3f} μs 的平均编程延迟。",
        '所有组的 NAND 执行使用同一张 P/E 300 的 256-WL 表。PACS 两组的 β 为 1，搜索预算为 256，两个读感知权重均为 0。',
        '延迟按 NVMe 入队到完成统计。相对延迟先逐 trace 计算百分比，再取中位数。负值表示 PACS-Full 延迟更低。', '',
        '## PACS-Full 相对 PACS-NoWL', '',
        *table(['倍率', *LATENCY.values()], relative_rows[MODE]), '',
        '同一 trace 的 PACS-Full 减 PACS-NoWL 延迟差取中位数，单位为 ms。', '',
        *table(['倍率', *LATENCY.values()], paired_ms_rows), '',
        '## PACS-Full 相对 LEPA', '',
        *table(['倍率', *LATENCY.values()], relative_rows['lepa']), '',
        '## 绝对延迟（ms）', '',
        '每个策略各自取 16 条 trace 的指标中位数。', '',
        *table(['倍率', '策略', *LATENCY.values()], absolute_rows, labels=2), '',
        '## GC 统计', '',
        *table(['倍率', '策略', 'GC 次数', 'GC 搬移页数', 'NAND 擦除次数'], gc_rows, labels=2), '',
        '逐 trace 指标、读写样本和原始结果 XML 的路径见 [metrics.json](metrics.json)。', '',
    ]
    (OUTPUT / 'comparison.md').write_text('\n'.join(report), encoding='utf-8')


def main():
    parser = argparse.ArgumentParser(description='Add PACS-NoWL to the 90% invalid-page arrival compression experiment.')
    parser.add_argument('--jobs', type=int, default=16)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    manifest, controls = setup()
    pilot = intensity.load_module('nowl_prefill_stats', intensity.PILOT / 'run_experiment.py')
    runners = {factor: intensity.load_module(f'nowl_{factor}', intensity.RELATED / 'run_experiment.py')
               for factor in FACTORS}
    for factor, runner in runners.items():
        runner.EXPERIMENT, runner.MODES = OUTPUT / f'{factor}x', {MODE: 'PACS'}
        runner.verify_inputs(TEMPLATE)
    traces = manifest['traces']
    order = sorted(traces, key=lambda trace: -(traces[trace]['reads'] + traces[trace]['writes']))
    cases, failed = {}, []
    with TemporaryDirectory(prefix='mqsim-nowl-device-') as workdir:
        device = intensity.device_template(workdir, MODE, 'PACS', manifest['policy_options'][MODE], TEMPLATE)
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            pending = {
                pool.submit(replay, runners[factor], trace, factor, device, pilot, manifest,
                            controls['per_trace'][trace]['factors'][factor]): (trace, factor)
                for trace in order for factor in FACTORS
            }
            for job in as_completed(pending):
                trace, factor = pending[job]
                try:
                    cases[trace, factor] = job.result()
                    print(f'[{len(cases)}/{len(pending)}] {factor}x {trace} PACS-NoWL verified', flush=True)
                except Exception as error:
                    failed.append((trace, factor))
                    print(f'FAILED {factor}x {trace}: {error!r}', flush=True)
    if failed:
        raise SystemExit(f'{len(failed)} cases failed validation: {failed}')
    summarize(cases, manifest, controls)


if __name__ == '__main__':
    main()
