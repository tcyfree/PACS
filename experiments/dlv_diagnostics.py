"""Validate and export passive DLV-GCOnly instrumentation for one replay case."""
import argparse
import csv
import gzip
import hashlib
import json
from pathlib import Path
from xml.etree import ElementTree as ET

STAGES = ('SQ_Wait_ns', 'Fetch_To_Enqueue_ns', 'Scheduler_ns',
          'Dispatch_To_Device_ns', 'Device_To_Host_ns')
DEPENDENCIES = ('Active_LPA_ns', 'Earlier_LPA_ns', 'Mapping_Lock_ns')


def check(equal, label):
    if not equal:
        raise ValueError(f'Inconsistent DLV diagnostic: {label}')


def load(case):
    metrics = json.loads((case / 'metrics.json').read_text())
    archive = case / metrics['result_xml']
    check(hashlib.sha256(archive.read_bytes()).hexdigest() == metrics['result_xml_sha256'], 'XML hash')
    with gzip.open(archive) as stream:
        xml = ET.parse(stream)
    check(metrics['mode'] == 'dlv-gconly', 'policy')
    return metrics, xml


def export(case, reference, output):
    m, xml = load(case)
    if reference:
        old, _ = load(reference)
        for key in ('trace', 'temperature_condition', 'factor', 'input_sha256', 'config_sha256',
                    'workload_template_sha256', 'coefficients_sha256', 'initial_block_pe',
                    'initial_invalid_pages', 'writes', 'reads', 'requests_completed',
                    'host_write_page_transactions', 'latency_sum_ns', 'latency', 'gc_executions', 'dlv'):
            check(m[key] == old[key], key)
    node = xml.find('.//DLV/Diagnostics')
    check(node is not None, 'missing Diagnostics section')
    d = {c.tag: int(c.text) for c in node}
    w = m['writes']
    check(w == d['NVMe_Writes'] and w > 0, 'write count')
    check(d['NVMe_Outstanding'] == d['SQ_Depth_End'] == 0, 'queue drain')
    check(d['SQ_Depth_Integral_ns'] == d['SQ_All_Wait_ns'], 'SQ area')
    check(sum(d[k] for k in STAGES) == d['Write_Response_ns'] == m['latency_sum_ns']['write'], 'response')
    check(d['Scheduler_ns'] == m['dlv']['Write_Queue_Wait_Total_ns'], 'scheduler')
    check(sum(d[k] for k in DEPENDENCIES) == m['dlv']['Write_Wait_LPA_ns'], 'LPA')
    check(d['Partially_Blocked_Writes'] <= min(d['Dependency_Blocked_Writes'], d['Multipage_Writes']), 'partial')
    for kind in ('Active', 'Mapping', 'Erase'):
        check(d[kind + '_Release_Pending'] == 0, kind)
    with output.open('w', newline='', encoding='utf-8-sig') as f:
        writer = csv.writer(f)
        writer.writerow(['group', 'metric', 'value', 'mean_ms_per_write', 'percent_of_write_response'])
        for key, value in d.items():
            group = ('stage' if key in STAGES else 'dependency' if key in DEPENDENCIES
                     else 'total' if key == 'Write_Response_ns' else 'counter')
            row = [group, key, value]
            if group != 'counter':
                row.extend((value / w / 1e6, value * 100 / d['Write_Response_ns']))
            writer.writerow(row)
        for key in ('GC', 'WL', 'Space', 'Eligible'):
            value = m['dlv'][f'Write_Wait_{key}_ns']
            writer.writerow(['other_scheduler_wait', key + '_ns', value, value / w / 1e6,
                             value * 100 / d['Write_Response_ns']])
        writer.writerow(['derived', 'SQ_Mean_Depth', d['SQ_Depth_Integral_ns'] / d['Observation_ns']])
        if d['Multipage_Writes']:
            writer.writerow(['derived', 'Partial_Percent_Of_Multipage',
                             100 * d['Partially_Blocked_Writes'] / d['Multipage_Writes']])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('case', type=Path)
    parser.add_argument('--reference', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    export(args.case, args.reference, args.output)
