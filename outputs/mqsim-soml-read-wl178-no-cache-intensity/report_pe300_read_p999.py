from concurrent.futures import ProcessPoolExecutor
import gzip
from statistics import median

import numpy as np

import run_experiment as intensity
from report_pe300 import LABELS, percent, table
from run_pe300 import FACTORS, MODES, OUTPUT, read
from scale_traces import file_sha256, write_json


latency = intensity.load_module('replay_latency', intensity.RELATED / 'run_experiment.py')


def read_p999(job):
    trace, factor, mode, case = job
    archive = OUTPUT / case['latency_samples'] / f'{trace}_latency_1.csv.gz'
    with gzip.open(archive, 'rb') as stream:
        samples = np.fromstring(stream.read().rstrip(b','), sep=',', dtype=np.uint64)
    assert samples.size == case['reads'], archive
    assert int(samples.sum()) / samples.size / 1e6 == case['latency']['average_read_latency_ms'], archive
    p99, p999 = latency.percentiles(samples, 990, 999)
    assert p99 == case['latency']['read_p99_latency_ms'], archive
    return (trace, factor, mode), p999


def main():
    source = OUTPUT / 'metrics.json'
    data = read(source)
    assert (data['run_count'], data['trace_count'], data['factors']) == (448, 16, FACTORS)
    jobs = [(trace, int(factor), mode, case) for trace, record in data['per_trace'].items()
            for factor, row in record['factors'].items() for mode, case in row['policies'].items()]
    with ProcessPoolExecutor(max_workers=8) as pool:
        tails = dict(pool.map(read_p999, jobs))
    assert len(tails) == data['run_count']

    by_trace = {}
    for trace in data['per_trace']:
        by_trace[trace] = {}
        for factor in FACTORS:
            values = {mode: tails[trace, factor, mode] for mode in MODES}
            differences = {mode: 100 * (value / values['lepa'] - 1) for mode, value in values.items()}
            by_trace[trace][str(factor)] = {'read_p999_latency_ms': values, 'change_vs_lepa_percent': differences}
    summary = {str(factor): {mode: median(row[str(factor)]['change_vs_lepa_percent'][mode]
                                         for row in by_trace.values()) for mode in MODES} for factor in FACTORS}
    result = OUTPUT / 'read-p999.json'
    write_json(result, {
        'run_count': len(tails), 'factors': FACTORS, 'source_metrics': source.name,
        'source_metrics_sha256': file_sha256(source),
        'definition': 'Nearest-rank P99.9 of the read-request device response time in milliseconds.',
        'median_change_vs_lepa_percent': summary, 'per_trace': by_trace,
    })
    rows = [[f'{factor}×', *(percent(summary[str(factor)][mode]) for mode in MODES)] for factor in FACTORS]
    print('\n'.join(table(['倍率', *(LABELS[mode] for mode in MODES)], rows)))
    print(f'{len(tails)} read P99.9 values verified. Results in {result}')


if __name__ == '__main__':
    main()
