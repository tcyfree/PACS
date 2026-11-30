import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import shutil
from statistics import median
from tempfile import TemporaryDirectory
from xml.etree import ElementTree as ET


spec = spec_from_file_location('prefill_factor_inputs', Path(__file__).with_name('run_all_factors.py'))
multifactor = module_from_spec(spec)
spec.loader.exec_module(multifactor)
single = multifactor.single
intensity = single.intensity
REFERENCE = multifactor.OUTPUT
OUTPUT = REFERENCE.with_name('mqsim-soml-read-pe300-invalid90-lepa-pacs-1x')
MODES = {'lepa': 'LEPA', 'pacs-full': 'PACS'}
PREFILL = 'Preconditioning_Invalid_Physical_Page_Percentage'
PERCENTAGE = 90


def setup(simulator):
    prior = single.read_json(REFERENCE / 'experiment.json')
    lepa = single.read_json(single.REFERENCE / 'experiment.json')
    template = OUTPUT / 'template'
    template.mkdir(parents=True, exist_ok=True)
    device = REFERENCE / 'template/ssdconfig.xml'
    assert single.file_sha256(device) == prior['template_sha256']['ssdconfig.xml'] == lepa['template_sha256']['ssdconfig.xml']
    if not (template / 'ssdconfig.xml').is_file():
        shutil.copy2(device, template / 'ssdconfig.xml')
    assert single.file_sha256(template / 'ssdconfig.xml') == prior['template_sha256']['ssdconfig.xml']
    source_workload = REFERENCE / 'template/workload.xml'
    assert single.file_sha256(source_workload) == prior['template_sha256']['workload.xml'] == lepa['template_sha256']['workload.xml']
    workload = ET.parse(source_workload)
    workload.find('.//Initial_Occupancy_Percentage').text = '0'
    workload.write(template / 'workload.xml', encoding='utf-8')
    binary = template / 'MQSim'
    if not binary.is_file():
        shutil.copy2(simulator or OUTPUT.parents[1] / 'MQSim', binary)
    if simulator:
        assert single.file_sha256(simulator) == single.file_sha256(binary), 'Simulator differs from frozen binary'

    cfg = ET.parse(template / 'ssdconfig.xml')
    assert cfg.findtext('.//Enabled_Preconditioning') == 'true'
    assert cfg.findtext('.//Die_No_Per_Chip') == '1' and workload.findtext('.//Die_IDs') == '0'
    planes = 1
    for tag in ('Flash_Channel_Count', 'Chip_No_Per_Channel', 'Die_No_Per_Chip', 'Plane_No_Per_Die'):
        planes *= int(cfg.findtext('.//' + tag))
    pages_per_plane = int(cfg.findtext('.//Block_No_Per_Plane')) * int(cfg.findtext('.//Page_No_Per_Block'))
    traces = {}
    for name, by_factor in prior['traces'].items():
        entry = by_factor['1']
        target = OUTPUT / 'sortedTrace' / f'{name}.csv'
        multifactor.stage_trace(target, entry, Path(entry['path']), 1)
        traces[name] = {**entry, 'path': str(target)}
    manifest = {
        'factor': 1, 'settings': prior['settings'],
        'prefill': {'target_percent': PERCENTAGE, 'planes': planes, 'pages_per_plane': pages_per_plane,
                    'invalid_pages_per_plane': pages_per_plane * PERCENTAGE // 100},
        'policy_options': {
            'lepa': {**lepa['policy_options']['lepa'], PREFILL: str(PERCENTAGE)},
            'pacs-full': {**prior['policy_options']['pacs-full'], PREFILL: str(PERCENTAGE),
                          'PACS_Read_Parallelism_Weight': '0', 'PACS_Read_Write_Interference_Weight': '0'},
        },
        'template_sha256': {name: single.file_sha256(template / name) for name in ('MQSim', 'ssdconfig.xml', 'workload.xml')},
        'traces': traces, 'effective_write_counts': prior['effective_write_counts'],
    }
    path = OUTPUT / 'experiment.json'
    if path.is_file():
        assert single.read_json(path) == manifest, 'Experiment inputs changed'
    else:
        single.write_json(path, manifest)
    return template, manifest


def verify_prefill(case, prefill, artifact_root=OUTPUT):
    node = ET.parse(artifact_root / case['result_xml']).find('./SSDDevice/SSDDevice.FTL')
    counts = {key: int(node.attrib['Precondition_' + key]) for key in
              ('Physical_Pages', 'Initial_Invalid_Pages', 'Initial_Valid_Pages', 'Initial_Free_Blocks')}
    assert counts['Physical_Pages'] == prefill['planes'] * prefill['pages_per_plane']
    assert counts['Initial_Invalid_Pages'] == prefill['planes'] * prefill['invalid_pages_per_plane']
    assert counts['Initial_Invalid_Pages'] + counts['Initial_Valid_Pages'] <= counts['Physical_Pages']
    counts['Initial_Invalid_Percent'] = 100 * counts['Initial_Invalid_Pages'] / counts['Physical_Pages']
    case['prefill'] = counts
    case['nand_erases'] = sum(int(value) for tag, value in node.attrib.items()
                              if tag.startswith('Issued_Flash_') and tag.endswith('_Erase_CMD'))
    return case


def summarize(cases, manifest):
    latency_keys = multifactor.LATENCY
    changes = {key: [] for key in latency_keys}
    lat_rows, gc_rows = [], []
    totals = {mode: {key: 0 for key in ('gc_executions', 'gc_moved_pages', 'nand_erases')} for mode in MODES}
    results = {}
    for trace in manifest['traces']:
        lepa, pacs = (cases[trace, mode] for mode in MODES)
        assert lepa['prefill'] == pacs['prefill']
        assert lepa['requests_completed'] == pacs['requests_completed']
        delta = {key: multifactor.percent_change(lepa['latency'][key], pacs['latency'][key]) for key in latency_keys}
        results[trace] = {'policies': {mode: cases[trace, mode] for mode in MODES}, 'pacs_vs_lepa_latency_percent': delta}
        for key, value in delta.items():
            changes[key].append(value)
        lat_rows.append([f'`{trace}`', *(f'{delta[key]:+.2f}%' for key in latency_keys)])
        for mode, case in zip(MODES, (lepa, pacs)):
            for key in totals[mode]:
                totals[mode][key] += case[key]
            gc_rows.append([f'`{trace}`', 'LEPA' if mode == 'lepa' else 'PACS-Full',
                            f"{case['gc_executions']:,}", f"{case['gc_moved_pages']:,}",
                            f"{case['nand_erases']:,}", f"{case['page_program_amplification']:.5f}×",
                            f"{case['latency']['p999_write_latency_ms']:.4f}", f"{case['latency']['read_p999_latency_ms']:.4f}"])
    medians = {key: {'median': median(values), 'lower': sum(value < 0 for value in values),
                     'equal': sum(value == 0 for value in values), 'higher': sum(value > 0 for value in values)}
               for key, values in changes.items()}
    prefill = next(iter(cases.values()))['prefill']
    single.write_json(OUTPUT / 'metrics.json', {
        'trace_count': len(results), 'run_count': len(cases), 'factor': 1, 'prefill': prefill,
        'gc_totals': totals, 'pacs_vs_lepa': medians, 'per_trace': results,
    })
    lat_rows.append(['**逐 trace 中位数**', *(f"**{medians[key]['median']:+.2f}%**" for key in latency_keys)])
    doc = [
        '# 90% 物理无效页预填充实验', '',
        f'{len(results)} 条完整 trace，1×，LEPA 对比普通 PACS-Full。P/E 300 单 Die、16 KiB TLC，关闭写缓存。',
        f"每组回放前有 {prefill['Initial_Invalid_Pages']:,} 个无效页，物理总页数为 {prefill['Physical_Pages']:,}。",
        f"实际无效比例为 {prefill['Initial_Invalid_Percent']:.6f}%。初始有效页 {prefill['Initial_Valid_Pages']:,} 个，空闲块池共 {prefill['Initial_Free_Blocks']:,} 块。", '',
        '## PACS-Full 相对 LEPA 的延迟变化', '',
        '逐 trace 计算 `100 × (PACS-Full / LEPA − 1)`，负值表示延迟下降。', '',
        *single.table(['Trace', *latency_keys.values()], lat_rows), '',
        '## GC 与尾延迟', '',
        *single.table(['Trace', '策略', 'GC 次数', 'GC 搬移页', 'NAND 擦除', '页编程放大',
                       '写 P99.9（ms）', '读 P99.9（ms）'], gc_rows, labels=2), '',
        '各 trace 的绝对延迟和读排队诊断保存在 [metrics.json](metrics.json)。', '',
    ]
    (OUTPUT / 'comparison.md').write_text('\n'.join(doc), encoding='utf-8')


def main():
    parser = argparse.ArgumentParser(description='Compare LEPA and PACS-Full on the 1x roster after 90% physical invalid-page prefill.')
    parser.add_argument('--simulator', type=Path)
    parser.add_argument('--jobs', type=int, default=12)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    template, manifest = setup(args.simulator)
    runner = intensity.load_module('invalid90_replay', intensity.RELATED / 'run_experiment.py')
    runner.EXPERIMENT, runner.MODES = OUTPUT, MODES
    runner.verify_inputs(template)
    pilot = intensity.load_module('invalid90_wl_decisions', intensity.PILOT / 'run_experiment.py')
    traces = manifest['traces']
    order = sorted(traces, key=lambda name: -(traces[name]['reads'] + traces[name]['writes']))
    with TemporaryDirectory(prefix='mqsim-invalid90-') as workdir:
        devices = {mode: intensity.device_template(workdir, mode, policy, manifest['policy_options'][mode], template)
                   for mode, policy in MODES.items()}

        def replay(trace, mode):
            details = traces[trace]
            case = runner.run_case(devices[mode], 'MQSim', trace, mode, details)
            assert case['host_write_page_transactions'] == manifest['effective_write_counts'][trace]['write_pages']
            case = intensity.verify_case(case, runner, trace, 1, mode, details, None, pilot, manifest, OUTPUT, template)
            return verify_prefill(single.read_report(runner, case, trace, OUTPUT), manifest['prefill'])

        cases, failures = {}, []
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            pending = {pool.submit(replay, trace, mode): (trace, mode) for trace in order for mode in MODES}
            for job in as_completed(pending):
                key = pending[job]
                try:
                    cases[key] = job.result()
                    print(f'[{len(cases)}/{len(pending)}] {key[0]} {key[1]} verified, GC {cases[key]["gc_executions"]}', flush=True)
                except Exception as error:
                    failures.append(key)
                    print(f'FAILED {key}: {error!r}', flush=True)
    if failures:
        raise SystemExit(f'{len(failures)} cases failed validation: {failures}')
    summarize(cases, manifest)


if __name__ == '__main__':
    main()
