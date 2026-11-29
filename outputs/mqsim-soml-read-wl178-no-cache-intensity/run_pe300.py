import argparse
from decimal import Decimal, ROUND_HALF_UP
from os.path import relpath
from pathlib import Path
import re
import shutil
from xml.etree import ElementTree as ET
from zipfile import ZipFile

import run_all_traces as full
from run_experiment import OUTPUT as ORIGINAL, TEMPLATE as BASE_TEMPLATE
from run_missing_factors import FACTORS, OUTPUT as PREVIOUS, read, record
from scale_traces import file_sha256


OUTPUT = ORIGINAL.with_name(ORIGINAL.name + '-pe300')
TEMPLATE = OUTPUT / 'template'
PROFILE = ORIGINAL.parents[1] / 'Micron_B47R_TLC_40C_PE300_WL256.xlsx'
MODES = ('baseline', 'lepa', 'pacs-nowl', 'pacs-full')
WL_TAG = 'Wordline_Program_Latencies'


def program_ns():
    with ZipFile(PROFILE) as workbook:
        sheets = ET.fromstring(workbook.read('xl/workbook.xml')).findall('.//{*}sheet')
        assert [sheet.get('name') for sheet in sheets] == ['PE300']
        sheet = ET.fromstring(workbook.read('xl/worksheets/sheet1.xml'))
    cells = {cell.get('r'): cell.findtext('{*}v') for cell in sheet.findall('.//{*}c')}
    assert Decimal(cells['B5']) == 300 and Decimal(cells['B6']) == Decimal('1459.57')
    assert Decimal(cells['B7']) == 2047
    assert [int(cells[f'A{row}']) for row in range(17, 273)] == list(range(256))
    program = [int(cells[f'E{row}']) for row in range(17, 273)]
    source = ET.parse(BASE_TEMPLATE / 'ssdconfig.xml').findtext('.//' + WL_TAG)
    base = [int(value) for value in source.split()]
    assert len(base) == len(program) == 256
    base_mean = Decimal(sum(base)) / len(base)
    scale = Decimal(587430) / (max(base) - base_mean)
    expected = [int((1459570 + scale * (value - base_mean)).to_integral_value(rounding=ROUND_HALF_UP))
                for value in base]
    assert program == expected and max(program) == 2047000
    return program


def freeze_template(program, reference):
    for name, digest in reference['template_sha256'].items():
        assert file_sha256(BASE_TEMPLATE / name) == digest
    TEMPLATE.mkdir(parents=True, exist_ok=True)
    for name in ('workload.xml', 'MQSim'):
        copy = TEMPLATE / name
        if not copy.exists():
            temporary = copy.with_suffix('.copy')
            shutil.copy2(BASE_TEMPLATE / name, temporary)
            temporary.replace(copy)
        assert file_sha256(copy) == reference['template_sha256'][name]
    lines = ['\t\t\t\t' + ' '.join(map(str, program[i:i+16])) for i in range(0, 256, 16)]
    replacement = '\n' + '\n'.join(lines) + '\n\t\t\t'
    base_config = (BASE_TEMPLATE / 'ssdconfig.xml').read_text()
    config, substitutions = re.subn(fr'(<{WL_TAG}>).*?(</{WL_TAG}>)',
                                    lambda match: match[1] + replacement + match[2], base_config, flags=re.S)
    assert substitutions == 1
    path = TEMPLATE / 'ssdconfig.xml'
    if path.exists():
        assert path.read_text() == config
    else:
        temporary = path.with_suffix('.tmp')
        temporary.write_text(config)
        temporary.replace(path)


def prepare():
    previous = read(PREVIOUS / 'experiment.json')
    prior_metrics = PREVIOUS / 'metrics.json'
    assert previous['factors'] == FACTORS and len(previous['trace_names']) == 16
    program = program_ns()
    freeze_template(program, previous)
    trace_path = PREVIOUS / previous['trace_manifest']
    assert file_sha256(trace_path) == previous['trace_manifest_sha256']
    traces = read(trace_path)['traces']
    assert list(traces) == previous['trace_names']
    for trace, timing in traces.items():
        assert set(timing) == {str(factor) for factor in FACTORS}
        for details in timing.values():
            source = Path(details['path'])
            info = source.stat()
            assert (info.st_size, info.st_mtime_ns) == (details['size'], details['mtime_ns']), (trace, source)
            assert file_sha256(source) == details['sha256'], source
    settings = {**previous['settings'], 'pe_cycles': 300, 'program_mean_ns': sum(program) / len(program),
                'program_max_ns': max(program), 'program_min_ns': min(program)}
    manifest = {
        'factors': FACTORS, 'trace_names': list(traces), 'settings': settings,
        'policy_options': {mode: previous['policy_options'][mode] for mode in MODES},
        'template_sha256': {name: file_sha256(TEMPLATE / name) for name in previous['template_sha256']},
        'wordline_profile': relpath(PROFILE, OUTPUT), 'wordline_profile_sha256': file_sha256(PROFILE),
        'trace_manifest': relpath(trace_path, OUTPUT), 'trace_manifest_sha256': previous['trace_manifest_sha256'],
        'comparison_metrics': relpath(prior_metrics, OUTPUT), 'comparison_sha256': file_sha256(prior_metrics),
        'archived_1x_count': 0,
    }
    record(OUTPUT / 'experiment.json', manifest)
    return manifest, traces


def main():
    parser = argparse.ArgumentParser(description='Replay all seven interval factors with the estimated P/E 300 WL table.')
    parser.add_argument('--jobs', type=int, default=20)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    if shutil.which('pigz') is None:
        parser.error('pigz is required to store lossless latency archives')
    manifest, traces = prepare()
    cases = {}
    full.replay_missing(cases, manifest, traces, OUTPUT, args.jobs, TEMPLATE)
    assert len(cases) == 16 * len(FACTORS) * len(MODES)
    full.summarize(cases, manifest, traces, OUTPUT)
    print(f'{len(cases)} verified P/E 300 cases. Results in {OUTPUT / "metrics.json"}', flush=True)


if __name__ == '__main__':
    main()
