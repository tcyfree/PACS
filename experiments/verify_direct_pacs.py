"""Audit every archived direct-formula case against its inventory and published latency CSV."""
import argparse
import csv
from collections import Counter
import gzip
from itertools import product
import json
from pathlib import Path
from xml.etree import ElementTree as ET

from run_wl178_traces import read_json, write_json, sha256
from wl178_replay_case import _expect, _verify_xml


def audit(out, jobs=None):
    progress = read_json(out/'progress.json')
    exp = read_json(out/'experiment.json')
    _expect(progress['status'], 'complete', 'scheduler status')
    _expect(progress['failed_groups'], {}, 'failed groups')
    if jobs is not None:
        _expect(progress['jobs'], jobs, 'workers')
    _expect(exp['policies'], ['pacs-full'], 'policy')
    _expect(set(exp['conditions']), {'PT-25_RT85', 'PT85_RT-25'}, 'temperatures')
    _expect(set(exp['interval_divisors']), {'1','0.5','0.2','0.1','0.05','0.01'}, 'factors')
    expected = set(product(exp['sources'], exp['interval_divisors'], exp['conditions'], exp['policies']))
    with (out/'latency-summary.csv').open() as stream:
        rows = list(csv.DictReader(stream))
    index = {(r['trace'],r['interval_factor'],r['temperature'],r['policy']):r for r in rows}
    _expect(set(index), expected, 'coverage')
    _expect(len(rows), len(expected), 'summary row count')
    _expect(progress['completed_runs'], len(rows), 'completed cases')
    model = 'B47R_DIRECT_READ10_WRITE14_CONTINUOUS_PE'
    devices = {}
    for c, profile in exp['profiles'].items():
        for k,h in profile['template_sha256'].items():
            path = out/'config'/c/k if k == 'pacs-full.xml' else out/'config'/k
            _expect(sha256(path),h,str(path))
        device = ET.parse(out/'config'/c/'pacs-full.xml').find('.//Device_Parameter_Set')
        _expect(device.findtext('.//Media_Latency_Model'),model,c)
        devices[c] = device
    samples, factors, source_totals = Counter(), Counter(), Counter()
    for (n,f,c,policy), r in index.items():
        group = out/'cases'/n/(f+'x')
        meta = read_json(group/'input.json')
        if f=='1' and c==exp['conditions'][0]:
            for key in ('raw_lines','malformed_rows','zero_sector_rows'):
                source_totals[key] += meta[key]
        case = group/c/policy
        m = read_json(case/'metrics.json')
        _expect((m['trace'],m['factor'],m['temperature_condition'],m['mode'],m['media_latency_model']),
                (n,f,c,policy,model),str(case))
        _expect(m['input_sha256'],meta['sha256'],str(group))
        hashes = exp['profiles'][c]['template_sha256']
        for key,file in [('config_sha256','pacs-full.xml'),('simulator_sha256','MQSim'),
                         ('workload_template_sha256','workload.xml'),('trace_tool_sha256','trace_tools')]:
            _expect(m[key],hashes[file],key)
        xml = case/'result.xml.gz'
        _expect(sha256(xml),m['result_xml_sha256'],str(xml))
        with gzip.open(xml,'rb') as archive:
            counters,total_ns = _verify_xml(archive,devices[c],meta,policy)
        for key,value in counters.items():
            _expect(m[key],value,key)
        _expect(sum(m['latency_sum_ns'].values()) % 2**64,total_ns,'sampled latency sum')
        for op in ('reads','writes'):
            _expect(int(r[op]),m[op],op)
            samples[op] += m[op]
        for key,value in m['latency'].items():
            _expect(float(r[key]) if r[key] else None,value,key)
        factors[f] += 1
    result = dict(status='verified',model=model,runs=len(rows),unique_traces=len(exp['sources']),
                  jobs=progress['jobs'],runs_by_factor=dict(factors),runs_by_condition=progress['runs_by_condition'],
                  request_samples=dict(samples),source_rows=dict(source_totals),empty_files=exp['empty_files'],
                  aliases=sum(len(s['aliases']) for s in exp['sources'].values()),
                  started_at=progress['started_at'],finished_at=progress['updated_at'],
                  summary_sha256=sha256(out/'latency-summary.csv'),manifest_sha256=sha256(out/'experiment.json'))
    write_json(out/'verification.json',result)
    print(json.dumps(result,ensure_ascii=False))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--jobs', type=int, help='Expected concurrency on the final scheduler run')
    args = parser.parse_args()
    audit(args.output, args.jobs)
