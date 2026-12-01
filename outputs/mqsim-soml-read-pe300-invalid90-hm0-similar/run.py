import argparse
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor, as_completed
import gzip
from hashlib import sha256
from importlib.util import module_from_spec, spec_from_file_location
import json
import os
from pathlib import Path
import shutil
from statistics import median
from xml.etree import ElementTree as ET

OUT = Path(__file__).resolve().parent
BASE = OUT.parent / 'mqsim-soml-read-pe300-invalid90-lepa-pacs-compressed-nowl'
FROZEN = OUT.parent / 'mqsim-soml-read-pe300-invalid90-lepa-pacs-compressed' / 'template'
PROFILES = OUT.parent / 'hm0-trace-similarity'
GROUPS = {
    'similar': ['wdev_0', '14', 'src2_0', 'prn_0', 'stg_0', '1617_1',
                'Ali_72h_858', 'Ali_72h_44', 'Ali_72h_9', 'Ali_24h_445'],
    'contrast': ['Ali_24h_538', 'Ali_24h_221', 'Ali_72h_212'],
    'reference': ['hm_0'],
}
FACTORS = {'1': 1, '0.5': 2, '0.2': 5, '0.1': 10, '0.05': 20, '0.01': 100}
MODES = ('pacs-nowl', 'pacs-full')
KEYS = ('average_write_latency_ms', 'p99_write_latency_ms', 'p999_write_latency_ms',
        'average_read_latency_ms', 'read_p99_latency_ms', 'read_p999_latency_ms')
HEADERS = ('平均写', '写 P99', '写 P99.9', '平均读', '读 P99', '读 P99.9')
LOAD = OUT.parent / 'mqsim-soml-read-wl178-no-cache-related-work-all-traces' / 'run_experiment.py'


def read(path):
    return json.loads(path.read_text())


def save(path, value):
    tmp = path.with_suffix('.tmp')
    tmp.write_text(json.dumps(value, ensure_ascii=False, indent=2, allow_nan=False) + '\n')
    tmp.replace(path)


def digest(path):
    h = sha256()
    with path.open('rb') as source:
        for block in iter(lambda: source.read(2**20), b''):
            h.update(block)
    return h.hexdigest()


def get_profiles():
    profiles = {}
    for filename in ('metrics.json', 'ali-metrics.json'):
        for row in read(PROFILES / filename)['per_trace'].values():
            profiles[Path(row['path']).stem] = row
    return profiles


def input_path(name, factor):
    return OUT / 'inputs' / (factor + 'x') / (name + '.csv')


def prepare_trace(name, profile, last_lba):
    marker = OUT / 'inputs' / (name + '.json')
    raw = Path(profile['path'])
    if marker.exists():
        meta = read(marker)
        assert digest(raw) == meta['raw_sha256']
        for factor in FACTORS:
            assert digest(input_path(name, factor)) == meta['factors'][factor]['sha256']
        return meta
    from contextlib import ExitStack
    tick = profile['timestamp_tick_ns']
    reads = writes = sectors = pages = multi = remapped = 0
    origin = previous = None
    ds = list(FACTORS.values())
    with ExitStack() as stack:
        outputs = [stack.enter_context(input_path(name, f).open('wb', buffering=2**20)) for f in FACTORS]
        raw_hash = sha256()
        with raw.open('rb', buffering=2**20) as source:
            for line in source:
                raw_hash.update(line)
                parts = line.split()
                if not parts:
                    continue
                time, device, addr, size, op = parts[:5]
                timestamp = int(time)
                if origin is None:
                    origin = timestamp
                assert previous is None or timestamp >= previous
                previous = timestamp
                ns = (timestamp - origin) * tick
                suffix = b' ' + b' '.join((device, addr, size, op)) + b'\n'
                for file, den in zip(outputs, ds):
                    file.write(str(1 + ns // den).encode() + suffix)
                length = int(size)
                assert 0 < length <= 65535
                sectors += length
                if op == b'1':
                    reads += 1
                else:
                    assert op == b'0'
                    writes += 1
                    lba = int(addr)
                    if lba > last_lba:
                        remapped += 1
                        lba %= last_lba
                    count = (lba % 32 + length + 31) // 32
                    if lba + length > last_lba + 1:
                        remaining = lba + length - last_lba - 1
                        count = ((lba % 32 + length - remaining + 31) // 32
                                 + (1 + remaining + 31) // 32)
                    multi += count > 1
                    pages += count
    assert (reads, writes) == (profile['reads'], profile['writes'])
    span = (previous - origin) * tick
    meta = {'source': str(raw), 'raw_sha256': raw_hash.hexdigest(), 'tick_ns': tick,
            'reads': reads, 'writes': writes, 'bytes': sectors * 512, 'multi_page_writes': multi,
            'write_pages': pages, 'remapped_writes': remapped,
            'factors': {f: {'path': str(input_path(name, f)), 'sha256': digest(input_path(name, f)),
                            'span_ns': span // den} for f, den in FACTORS.items()}}
    save(marker, meta)
    print('Input verified', name, reads + writes, flush=True)
    return meta


def load_runner(factor):
    spec = spec_from_file_location('replay_' + factor, LOAD)
    runner = module_from_spec(spec)
    spec.loader.exec_module(runner)
    runner.EXPERIMENT = OUT / (factor + 'x')
    runner.MODES = dict.fromkeys(MODES, 'PACS')
    return runner


def make_devices(ref, historical):
    for name, digest_value in ref['template_sha256'].items():
        assert digest(FROZEN / name) == digest_value
    sample = historical['per_trace']['hm_0']['factors']['0.2']['policies']
    for mode in MODES:
        folder = OUT / 'templates' / mode
        folder.mkdir(parents=True, exist_ok=True)
        tree = ET.parse((BASE / sample[mode]['result_xml']).parent / 'ssdconfig.xml')
        for key, val in ref['policy_options'][mode].items():
            assert tree.findtext('.//' + key) == val
        assert tree.findtext('.//PACS_Enabled') == 'true'
        tree.find('.//PACS_Enabled').text = 'false'  # The shared runner enables the selected policy.
        tree.write(folder / 'ssdconfig.xml', encoding='utf-8')
        shutil.copyfile(FROZEN / 'workload.xml', folder / 'workload.xml')
        if not (folder / 'MQSim').exists():
            os.link(FROZEN / 'MQSim', folder / 'MQSim')
        assert digest(folder / 'MQSim') == ref['template_sha256']['MQSim']
    trees = [ET.parse(OUT / 'templates' / mode / 'ssdconfig.xml') for mode in MODES]
    for tree in trees:
        tree.find('.//PACS_Use_Average_Program_Latency').text = 'false'
    assert ET.tostring(trees[0].getroot()) == ET.tostring(trees[1].getroot())


def run_one(runner, name, factor, mode, meta, init):
    directory = runner.EXPERIMENT / 'run' / (name + '-' + mode)
    marker = directory / 'verified.json'
    info = {**meta, **meta['factors'][factor]}
    if marker.exists():
        result = read(marker)
        assert result['input_sha256'] == info['sha256']
        return result
    result = runner.run_case(OUT / 'templates' / mode, 'MQSim', name, mode, info)
    assert result['host_write_page_transactions'] == meta['write_pages'], (name, result['host_write_page_transactions'], meta['write_pages'])
    assert result['policy_counters']['Program_Latency_Source'] == ('CONFIGURED' if mode == 'pacs-full' else 'AVERAGE')
    assert result['policy_counters']['Average_Program_Latency_ns'] == '1459570'
    root = ET.parse(runner.EXPERIMENT / result['result_xml'])
    ftl = root.find('./SSDDevice/SSDDevice.FTL')
    for key in ('Physical_Pages', 'Initial_Invalid_Pages', 'Initial_Free_Blocks'):
        assert int(ftl.get('Precondition_' + key)) == init[key]
    result['prefill'] = {key: int(ftl.get('Precondition_' + key)) for key in
                         ('Physical_Pages','Initial_Invalid_Pages','Initial_Valid_Pages','Initial_Free_Blocks')}
    for key in ('log', 'result_xml', 'latency_samples'):
        result[key] = str((runner.EXPERIMENT / result[key]).relative_to(OUT))
    sample_dir = OUT / result['latency_samples']
    path = sample_dir / (name + '_latency_1.csv')
    # Also allow a restart during archival.
    if path.exists():
        arr = runner.sample_array(path, info['reads'])
    else:
        with gzip.open(str(path) + '.gz', 'rb') as stream:
            arr = runner.np.fromstring(stream.read().rstrip(b','), sep=',', dtype=runner.np.uint64)
        assert arr.size == info['reads']
    result['latency']['read_p999_latency_ms'] = runner.percentiles(arr, 999)[0]
    for idx in range(4):
        path = sample_dir / f'{name}_latency_{idx}.csv'
        target = Path(str(path) + '.gz')
        if path.exists():
            tmp = target.with_suffix('.tmp')
            with path.open('rb') as src, gzip.open(tmp, 'wb', compresslevel=1) as dst:
                shutil.copyfileobj(src, dst, length=2**20)
            tmp.replace(target)
            path.unlink()
        assert target.stat().st_size > 0
    result['sample_format'] = 'gzip'
    result['input_sha256'] = info['sha256']
    save(marker, result)
    return result


def table(headers, rows):
    return ['| ' + ' | '.join(row) + ' |' for row in
            [headers, ['---'] * len(headers), *rows]]


def report(cases, historical):
    per_trace = {}
    for group, names in GROUPS.items():
        for name in names:
            factors = {}
            for f in FACTORS:
                if group == 'reference':
                    modes = {}
                    for mode in MODES:
                        record = historical['per_trace'][name]['factors'][f]['policies'][mode].copy()
                        for key in ('log', 'result_xml', 'latency_samples'):
                            record[key] = os.path.relpath(BASE / record[key], OUT)
                        modes[mode] = record
                else:
                    modes = {mode: cases[name, f, mode] for mode in MODES}
                    assert modes[MODES[0]]['input_sha256'] == modes[MODES[1]]['input_sha256']
                    assert modes[MODES[0]]['prefill'] == modes[MODES[1]]['prefill']
                no, full = [modes[m]['latency'] for m in MODES]
                factors[f] = {'policies': modes, 'full_vs_nowl_percent': {k: 100*(full[k]/no[k]-1) for k in KEYS}}
            per_trace[name] = {'group': group, 'factors': factors}
    medians = {}
    rows = []
    for f in FACTORS:
        ds = [per_trace[name]['factors'][f]['full_vs_nowl_percent'] for name in GROUPS['similar']]
        medians[f] = {k: {'median': median(d[k] for d in ds), 'lower': sum(d[k] < 0 for d in ds)}
                      for k in KEYS}
        rows.append([f + '×', *(f"{medians[f][k]['median']:+.2f}%" for k in KEYS)])
    save(OUT / 'metrics.json', {'new_replays': len(cases), 'reused_replays': 12, 'groups': GROUPS,
         'factors': list(FACTORS), 'similar_summary': medians, 'per_trace': per_trace})
    doc = ['# 与 hm_0 负载相近的 trace 压缩回放', '',
           'P/E 300、256 WL、16 KiB TLC、4 通道、每通道 2 个芯片、每芯片 1 个 Die，每 Die 2 个 Plane，关闭数据缓存，预填充 90% 物理无效页。',
           '两组均执行逐 WL NAND 延迟。PACS-NoWL 使用平均 tPROG 预测，PACS-Full 使用逐 WL 预测。两个读感知权重均为 0。',
           '下表为 100 × (Full / NoWL − 1)，负值表示 Full 延迟更低。平均和分位数由 NVMe 入队至完成的原始请求延迟计算，分位数采用最近秩。', '',
           '## 10 条相似候选的逐 trace 中位数', '', *table(['请求间隔倍率',*HEADERS],rows),
           '', '相似候选来自此前三个目录的筛选。另列出的 3 条补充对照和原始参照 hm_0 单独报告。']
    for group, names in GROUPS.items():
        doc.extend(['', '## ' + {'similar':'相似候选','contrast':'补充对照','reference':'hm_0 参照'}[group]])
        for name in names:
            rows = [[f + '×', *(f"{per_trace[name]['factors'][f]['full_vs_nowl_percent'][k]:+.2f}%" for k in KEYS)] for f in FACTORS]
            doc.extend(['','### ' + name,'',*table(['倍率',*HEADERS],rows)])
            absolute = []
            for f in FACTORS:
                pair = per_trace[name]['factors'][f]['policies']
                for mode, label in zip(MODES, ('PACS-NoWL', 'PACS-Full')):
                    absolute.append([f + '×', label, *(f"{pair[mode]['latency'][k]:.4f}" for k in KEYS)])
            doc.extend(['', '<details><summary>两组各项绝对延迟（ms）</summary>', '',
                        *table(['倍率', '策略', *HEADERS], absolute), '', '</details>'])
    (OUT / 'comparison.md').write_text('\n'.join(doc) + '\n')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--jobs', type=int, default=10)
    args = ap.parse_args()
    assert args.jobs > 0
    ref, historical = [read(BASE / x) for x in ('experiment.json','metrics.json')]
    profiles = get_profiles()
    names = GROUPS['similar'] + GROUPS['contrast']
    make_devices(ref, historical)
    for f in FACTORS:
        input_path(names[0], f).parent.mkdir(parents=True, exist_ok=True)
    runners = {f: load_runner(f) for f in FACTORS}
    cases, metadata = {}, {}
    with ThreadPoolExecutor(max_workers=args.jobs) as sims, ProcessPoolExecutor(max_workers=4) as prep:
        batches = {prep.submit(prepare_trace, n, profiles[n], ref['settings']['logical_sectors'] - 1): n
                   for n in names}
        pending = {}
        for batch in as_completed(batches):
            n = batches[batch]
            metadata[n] = batch.result()
            for f in FACTORS:
                for mode in MODES:
                    job = sims.submit(run_one, runners[f], n, f, mode, metadata[n], historical['prefill'])
                    pending[job] = (n, f, mode)
        save(OUT / 'experiment.json', {'groups': GROUPS, 'factors': FACTORS, 'factor_values_are_denominators': True,
             'timestamp_rule': '1 + floor((raw_timestamp - first_raw_timestamp) * tick_ns / denominator)',
             'settings': ref['settings'], 'prefill': ref['prefill'], 'template_sha256': ref['template_sha256'],
             'options': {m: ref['policy_options'][m] for m in MODES}, 'traces': metadata,
             'reference_metrics': str(BASE/'metrics.json'), 'reference_metrics_sha256': digest(BASE/'metrics.json')})
        failures = []
        for job in as_completed(pending):
            key = pending[job]
            try:
                cases[key] = job.result()
                print('Verified', len(cases), '/', len(pending), *key, flush=True)
            except Exception as exc:
                failures.append((key, repr(exc)))
                print('FAILED', *key, repr(exc), flush=True)
    if failures:
        raise RuntimeError(failures)
    report(cases, historical)
    print('Complete', len(cases), 'new cases', flush=True)


if __name__ == '__main__':
    main()
