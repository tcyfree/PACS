import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from hashlib import sha256
from importlib.util import module_from_spec, spec_from_file_location
from os.path import relpath
from pathlib import Path
import shutil
from statistics import median
from tempfile import TemporaryDirectory
from xml.etree import ElementTree as ET


spec = spec_from_file_location('prefill_reference', Path(__file__).with_name('run_invalid_prefill.py'))
prefill = module_from_spec(spec)
spec.loader.exec_module(prefill)
single = prefill.single
intensity = prefill.intensity
OUTPUT = prefill.OUTPUT.with_name('mqsim-soml-read-pe300-invalid90-lepa-pacs-compressed')
DENOMINATORS = {'0.5': 2, '0.2': 5, '0.1': 10, '0.05': 20, '0.01': 100}
LABELS = {'lepa': 'LEPA', 'pacs-full': 'PACS-Full'}
LATENCY = prefill.multifactor.LATENCY


def setup(simulator):
    source = single.read_json(prefill.OUTPUT / 'experiment.json')
    control = single.read_json(prefill.OUTPUT / 'metrics.json')
    assert control['factor'] == source['factor'] == 1
    assert control['per_trace'].keys() == source['traces'].keys()
    assert control['run_count'] == len(source['traces']) * len(LABELS)
    assert source['prefill']['target_percent'] == 90
    template = OUTPUT / 'template'
    template.mkdir(parents=True, exist_ok=True)
    for name, digest in source['template_sha256'].items():
        if not (template / name).is_file():
            shutil.copy2(prefill.OUTPUT / 'template' / name, template / name)
        assert single.file_sha256(template / name) == digest, name
    if simulator:
        assert single.file_sha256(simulator) == source['template_sha256']['MQSim'], 'Simulator differs from the 1x binary'

    traces = {}
    for trace, entry in source['traces'].items():
        target = OUTPUT / 'sortedTrace' / f'{trace}.csv'
        prefill.multifactor.stage_trace(target, entry, Path(entry['path']), 1)
        traces[trace] = {**entry, 'path': str(target)}
    manifest = {
        'settings': source['settings'], 'prefill': source['prefill'],
        'policy_options': source['policy_options'], 'template_sha256': source['template_sha256'],
        'timestamp_transform': 't0 + floor((t - t0) / denominator)',
        'denominators': DENOMINATORS, 'traces': traces, 'effective_write_counts': source['effective_write_counts'],
        'reference_metrics_sha256': single.file_sha256(prefill.OUTPUT / 'metrics.json'),
    }
    path = OUTPUT / 'experiment.json'
    if path.is_file():
        assert single.read_json(path) == manifest, 'Experiment inputs changed'
    else:
        single.write_json(path, manifest)
    return template, manifest, control


def compress_trace(original, denominator, output):
    origin = original['first_timestamp_ns']
    previous = None
    reads = writes = ties = 0
    payload_sha, trace_sha = sha256(), sha256()
    with Path(original['path']).open('rb', buffering=2**20) as src, output.open('wb', buffering=2**20) as dst:
        for row in src:
            timestamp, space, payload = row.partition(b' ')
            scaled = origin + (int(timestamp) - origin) // denominator
            assert previous is None or scaled >= previous
            ties += scaled == previous
            previous = scaled
            operation = payload.rsplit(None, 1)[-1]
            assert operation in (b'0', b'1')
            writes += operation == b'0'
            reads += operation == b'1'
            line = str(scaled).encode('ascii') + space + payload
            payload_sha.update(payload)
            trace_sha.update(line)
            dst.write(line)
    assert previous == origin + original['span_ns'] // denominator
    assert (reads, writes) == (original['reads'], original['writes'])
    assert payload_sha.hexdigest() == original['payload_sha256']
    digest = trace_sha.hexdigest()
    assert single.file_sha256(output) == digest
    return {'sha256': digest, 'payload_sha256': payload_sha.hexdigest(),
            'first_timestamp_ns': origin, 'last_timestamp_ns': previous, 'span_ns': previous - origin,
            'size': output.stat().st_size, 'zero_interval_pairs': ties}


def replay_pair(runner, trace, factor, devices, pilot, manifest):
    folder = runner.EXPERIMENT
    original = manifest['traces'][trace]
    details_path = folder / 'trace_metadata' / f'{trace}.json'
    details_path.parent.mkdir(exist_ok=True)
    with TemporaryDirectory(prefix='mqsim-compressed-trace-') as workdir:
        target = Path(workdir) / f'{trace}.csv'
        completed = {mode: (folder / 'run' / f'{trace}-{mode}' / 'metrics.json').is_file() for mode in LABELS}
        if all(completed.values()):
            scaled = single.read_json(details_path)
        else:
            scaled = compress_trace(original, DENOMINATORS[factor], target)
            if details_path.is_file():
                assert single.read_json(details_path) == scaled, (trace, factor)
            else:
                single.write_json(details_path, scaled)
        results = {}
        for mode in LABELS:
            trace_path = str(target)
            if completed[mode]:
                path = folder / 'run' / f'{trace}-{mode}' / 'workload.xml'
                trace_path = ET.parse(path).findtext('.//File_Path')
            timing = {**original, **scaled, 'path': trace_path}
            case = runner.run_case(devices[mode], 'MQSim', trace, mode, timing)
            assert case['host_write_page_transactions'] == manifest['effective_write_counts'][trace]['write_pages']
            case = intensity.verify_case(case, runner, trace, float(factor), mode, timing, None, pilot, manifest,
                                         folder, OUTPUT / 'template')
            case = single.read_report(runner, case, trace, folder)
            results[mode] = prefill.verify_prefill(case, manifest['prefill'], folder)
        return scaled, results


def summarize(results, scaled, control, manifest):
    summaries = {}
    per_trace = {trace: {'factors': {}} for trace in manifest['traces']}
    relative_rows, absolute_rows, gc_rows = [], [], []
    for factor in ('1', *DENOMINATORS):
        batch = results[factor]
        changes = {key: [] for key in LATENCY}
        absolute = {mode: {key: [] for key in LATENCY} for mode in LABELS}
        gc_totals = {mode: {key: 0 for key in ('gc_executions', 'gc_moved_pages', 'nand_erases')} for mode in LABELS}
        for trace, cases in batch.items():
            before, after = (cases[mode]['latency'] for mode in LABELS)
            delta = {k: prefill.multifactor.percent_change(before[k], after[k]) for k in LATENCY}
            for key, value in delta.items():
                changes[key].append(value)
            policies = {}
            for mode, case in cases.items():
                assert case['prefill'] == control['prefill']
                assert case['requests_completed'] == sum(manifest['traces'][trace][k] for k in ('reads','writes'))
                for key in LATENCY:
                    absolute[mode][key].append(case['latency'][key])
                for key in gc_totals[mode]:
                    gc_totals[mode][key] += case[key]
                folder = prefill.OUTPUT if factor == '1' else OUTPUT / f'{factor}x'
                paths = {key: relpath(folder / case[key], OUTPUT) for key in ('result_xml', 'latency_samples', 'log')}
                policies[mode] = {**case, **paths}
            per_trace[trace]['factors'][factor] = {'policies': policies, 'pacs_vs_lepa_latency_percent': delta}
            if factor != '1':
                per_trace[trace]['factors'][factor]['compressed_trace'] = scaled[factor, trace]
        delta_median = {k: {'median': median(values), 'lower': sum(v < 0 for v in values),
                            'equal': sum(v == 0 for v in values), 'higher': sum(v > 0 for v in values)}
                        for k, values in changes.items()}
        abs_median = {mode: {k: median(absolute[mode][k]) for k in LATENCY} for mode in LABELS}
        summaries[factor] = {'pacs_vs_lepa_latency_percent': delta_median, 'latency_median_ms': abs_median,
                             'gc_totals': gc_totals}
        relative_rows.append([f'{factor}×', *(f"{delta_median[k]['median']:+.2f}%" for k in LATENCY)])
        for mode in LABELS:
            absolute_rows.append([f'{factor}×', LABELS[mode], *(f'{abs_median[mode][k]:.4f}' for k in LATENCY)])
            gc_rows.append([f'{factor}×', LABELS[mode], *(f'{v:,}' for v in gc_totals[mode].values())])
    new_runs = sum(len(by_trace) for factor, by_trace in results.items() if factor != '1') * len(LABELS)
    single.write_json(OUTPUT / 'metrics.json', {
        'new_replays': new_runs, 'reused_1x_replays': control['run_count'], 'trace_count': len(per_trace),
        'factors': ['1', *DENOMINATORS], 'prefill': control['prefill'], 'summary_by_factor': summaries, 'per_trace': per_trace,
    })
    doc = [
        '# 90% 无效页预填充后的到达间隔压缩', '',
        f'{len(per_trace)} 条 trace，LEPA 对比普通 PACS-Full，新增 {new_runs} 组。1× 来自同配置的既有回放。',
        '压缩时间戳使用 `t0 + floor((t − t0) / d)`，时间单位为 ns，同一时间戳的请求保持文件顺序。',
        '设备为 P/E 300 单 Die、16 KiB TLC，关闭写缓存，按物理页预填充 90% 无效页。', '',
        '## PACS-Full 相对 LEPA', '',
        '这六项延迟均按 NVMe 入队至完成统计。先对同一 trace 和倍率计算延迟变化百分比，再取逐 trace 中位数。', '',
        *single.table(['倍率', *LATENCY.values()], relative_rows), '',
        '## 绝对延迟（ms）', '',
        '每个策略各自取 16 条 trace 的指标中位数。', '',
        *single.table(['倍率', '策略', *LATENCY.values()], absolute_rows, labels=2), '',
        '## GC 统计', '',
        *single.table(['倍率', '策略', 'GC 次数', 'GC 搬移页数', 'NAND 擦除次数'], gc_rows, labels=2), '',
        '逐 trace 结果和压缩前后验证数据见 [metrics.json](metrics.json)。', '',
    ]
    (OUTPUT / 'comparison.md').write_text('\n'.join(doc), encoding='utf-8')


def main():
    parser = argparse.ArgumentParser(description='Replay compressed arrivals with 90% invalid physical pages.')
    parser.add_argument('--jobs', type=int, default=16)
    parser.add_argument('--simulator', type=Path)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    template, manifest, control = setup(args.simulator)
    pilot = intensity.load_module('compressed_wl_decisions', intensity.PILOT / 'run_experiment.py')
    runners = {factor: intensity.load_module(f'compressed_replay_{d}', intensity.RELATED / 'run_experiment.py')
               for factor, d in DENOMINATORS.items()}
    for factor, runner in runners.items():
        runner.EXPERIMENT, runner.MODES = OUTPUT / f'{factor}x', prefill.MODES
        runner.EXPERIMENT.mkdir(exist_ok=True)
        runner.verify_inputs(template)
    traces = manifest['traces']
    order = sorted(traces, key=lambda trace: -(traces[trace]['reads'] + traces[trace]['writes']))
    results = {'1': {trace: group['policies'] for trace, group in control['per_trace'].items()},
               **{factor: {} for factor in DENOMINATORS}}
    scaled, failures = {}, []
    with TemporaryDirectory(prefix='mqsim-compressed-devices-') as workdir:
        devices = {mode: intensity.device_template(workdir, mode, policy, manifest['policy_options'][mode], template)
                   for mode, policy in prefill.MODES.items()}
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            pending = {pool.submit(replay_pair, runners[factor], trace, factor, devices, pilot, manifest): (factor, trace)
                       for trace in order for factor in DENOMINATORS}
            for job in as_completed(pending):
                factor, trace = pending[job]
                try:
                    scaled[factor, trace], results[factor][trace] = job.result()
                    print(f'[{2 * len(scaled)}/{2 * len(pending)}] {factor}x {trace} both policies verified', flush=True)
                except Exception as error:
                    failures.append((factor, trace))
                    print(f'FAILED {factor}x {trace}: {error!r}', flush=True)
    if failures:
        raise SystemExit(f'{len(failures)} trace/factor pairs failed validation: {failures}')
    summarize(results, scaled, control, manifest)


if __name__ == '__main__':
    main()
