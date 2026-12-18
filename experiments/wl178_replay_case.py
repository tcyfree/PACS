"""Run and verify one WL178 temperature / PACS policy / trace / interval case."""

from contextlib import ExitStack
import csv
from decimal import Decimal, ROUND_HALF_UP
import gzip
import hashlib
import json
import os
import shutil
import subprocess
import tempfile
import time
from functools import lru_cache
from math import prod
from pathlib import Path
from xml.etree import ElementTree as ET


PACS_EXACT_MODEL = 'PACS_EXACT_PE'
B47R_DIRECT_MODEL = 'B47R_DIRECT_READ10_WRITE14_CONTINUOUS_PE'
READ_COEFFICIENTS = 'PACS_Read_Coefficients_File'
PROGRAM_COEFFICIENTS = 'PACS_Program_Coefficients_File'
AVERAGE_LATENCY_FLAG = 'PACS_Use_Average_Latency'
PACS_POLICIES = {'pacs-avg': 'PACS-Avg', 'pacs-fine': 'PACS-Fine', 'pacs-fine-space': 'PACS-Fine-Space'}
LB_POLICIES = {'lb': 'LB', 'lb-avg': 'LB-Avg', 'lb-fine': 'LB-Fine',
               'lb-fine-space': 'LB-Fine-Space', 'lb-fine-space-r': 'LB-Fine-Space-R',
               'lb-fine-space-req': 'LB-Fine-Space-Req', 'lb-fine-space-req-ra': 'LB-Fine-Space-Req-RA',
               'lb-fine-space-req-ra-v2': 'LB-Fine-Space-Req-RA-V2',
               'lb-fine-space-req-ra-v3': 'LB-Fine-Space-Req-RA-V3'}
LB_RA_POLICIES = ('lb-fine-space-req-ra', 'lb-fine-space-req-ra-v2', 'lb-fine-space-req-ra-v3')
LB_BEAM_POLICIES = ('lb-fine-space-req', *LB_RA_POLICIES)
LB_REMAINING_POLICIES = ('lb-fine-space-r', *LB_BEAM_POLICIES)
RA_FIELDS = ('Read_Alpha', 'Future_Mean_Read_ns', 'Planned_Read_Peak_Sum', 'Planned_Read_Conflict_Pairs')
RA_GROUP_FIELDS = ('Read_Group_Pages', 'Planned_Group_Conflict_Pairs', 'Single_Page_Selections',
                   'Single_Page_Group_Conflict_Pairs')
READ_CONFLICT_FIELDS = ('Multipage_NAND_Read_Requests', 'Multipage_Requests_With_Die_Collision',
                        'Multipage_Read_Die_Collision_Percent')
LB_SPACE_POLICIES = ('lb-fine-space', *LB_REMAINING_POLICIES)
BEAM_FIELDS = ('Beam_Width', 'Beam_Requests', 'Beam_Planned_Requests', 'Beam_Committed_Requests',
               'Beam_Pages', 'Beam_Expansions', 'Beam_Changed_Selections')
REMAINING_FIELDS = ('In_Flight_Candidates', 'Remaining_Changed_Selections')
WL_OVERRIDE_FIELDS = ('WL_Higher_Load', 'WL_Lower_Load', 'WL_Strict_Override')
LB_DECISION_FIELDS = ('Single_Candidate', 'All_Loads_Equal', 'Min_Load_Tied_Dies',
                      'Target_Plane_Only', 'Target_Tied_Die', 'Target_Higher_Load',
                      'Drop_Load_Changed', 'Drop_Read_Changed', 'Drop_Program_Changed', 'Drop_Erase_Changed',
                      'Drop_Target_WL_Changed', 'Drop_Target_WL_Die_Changed', 'Average_Changed', 'Average_Load_Changed') + WL_OVERRIDE_FIELDS
DLV_POLICIES = ('dlv', 'dlv-gconly', 'dlv-lb')
REPLAY_POLICIES = (*PACS_POLICIES, 'baseline', 'slacker-wl', *LB_POLICIES, 'qstr-med', *DLV_POLICIES, 'hsap')


def coefficient_files(device, config):
    files = {}
    for tag in (READ_COEFFICIENTS, PROGRAM_COEFFICIENTS):
        text = device.findtext('.//' + tag)
        if not text:
            raise ValueError(f'{config} requires {tag}')
        files[tag] = (config.parent / text).resolve(strict=True)
    return files


def exact_program_mean(program_file):
    with program_file.open(encoding='utf-8-sig', newline='') as stream:
        values = [int((Decimal(row['b0_us']) * 1000).to_integral_value(rounding=ROUND_HALF_UP))
                  for row in csv.DictReader(stream)]
    _expect(len(values), 178, 'PACS program coefficient rows')
    return sum(values) // len(values)


def _sha256(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.hexdigest()


@lru_cache(maxsize=32)
def _template_hash(path, size, modified_ns):
    # Identical immutable templates are shared by every run in the sweep.
    return _sha256(path)


def _fingerprint(path):
    stat = path.stat()
    return _template_hash(path, stat.st_size, stat.st_mtime_ns)


@lru_cache(maxsize=32)
def _exact_anchor_mean(path, _file_hash, prefix):
    reads = prefix == 'a'
    rows = 0
    total_ns = 0
    with path.open(encoding='utf-8-sig', newline='') as stream:
        for row in csv.DictReader(stream):
            rows += 1
            anchor_ns = 0
            for i in range(4):
                coefficient_ns = Decimal(row[f'{prefix}{i}_us']) * 1000
                anchor_ns += int(coefficient_ns.to_integral_value(rounding=ROUND_HALF_UP))
                total_ns += max(85_000, min(1_099_000, anchor_ns)) if reads else anchor_ns
    _expect(rows, 8544 if reads else 178, f'{path.name} coefficient rows')
    sample_count = 4 * rows
    return (total_ns + sample_count // 2) // sample_count


def exact_average_latencies(files):
    read_file, program_file = files[READ_COEFFICIENTS], files[PROGRAM_COEFFICIENTS]
    return dict(average_read_latency_ns=_exact_anchor_mean(read_file, _fingerprint(read_file), 'a'),
                average_program_latency_ns=_exact_anchor_mean(program_file, _fingerprint(program_file), 'b'))


def _expect(actual, expected, label):
    if actual != expected:
        raise ValueError(f'{label}: expected {expected!r}, observed {actual!r}')


def _samples(tool, path, count, descriptor=None):
    # trace_tools checks the exact number of samples and sums them in 128 bits.
    descriptors = () if descriptor is None else (descriptor,)
    raw = subprocess.check_output([str(tool), 'samples', str(path), str(count)], text=True, pass_fds=descriptors)
    total, p99, p999 = raw.split()
    total = int(total)
    if not count:
        _expect((total, p99, p999), (0, 'null', 'null'), str(path))
        return 0, (None, None, None)
    return total, (total / count / 1e6, int(p99) / 1e6, int(p999) / 1e6)


def _verify_temperature_profile(root, expected):
    phases = []
    for node in root.findall('./SSDDevice/Temperature_Profile/Phase'):
        temperature = int(node.findtext('Temperature_C'))
        reads = {int(read.get('PT_C')): int(read.get('Pages')) for read in node.findall('Read')}
        _expect(set(reads), {-25, 0, 55, 85}, 'program temperature counters')
        total = int(node.findtext('Read_Pages'))
        cross = int(node.findtext('Cross_Temperature_Read_Pages'))
        without_pt = int(node.findtext('Reads_Without_PT'))
        _expect(total, sum(reads.values()) + without_pt, 'NAND page reads')
        _expect(cross, total - without_pt - reads[temperature], 'cross-temperature NAND page reads')
        phases.append({'time_ns': int(node.findtext('Time_ns')), 'temperature_c': temperature,
                       'read_pages': total, 'cross_temperature_read_pages': cross,
                       'program_pages': int(node.findtext('Program_Pages')),
                       'reads_without_pt': without_pt, 'reads_by_pt_c': reads})
    _expect([(phase['time_ns'], phase['temperature_c']) for phase in phases], expected, 'actual NAND temperature phases')
    reads = sum(phase['read_pages'] for phase in phases)
    cross = sum(phase['cross_temperature_read_pages'] for phase in phases)
    without_pt = sum(phase['reads_without_pt'] for phase in phases)
    reads_with_pt = reads - without_pt
    return {'temperature_phases': phases, 'nand_read_pages': reads, 'cross_temperature_read_pages': cross,
            'nand_reads_without_pt': without_pt,
            'cross_temperature_read_ratio': cross / reads_with_pt if reads_with_pt else None}


def _verify_fixed_temperature(root, device, initial_valid):
    initial = int(device.findtext('.//Initial_Temperature'))
    operating = int(device.findtext('.//Operating_Temperature'))
    for tag, expected in [('Temperature_Mode', 'FIXED'), ('Initial_Temperature', str(initial)),
                          ('Operating_Temperature', str(operating))]:
        _expect(root.findtext('./SSDDevice/' + tag), expected, tag)
    results = _verify_temperature_profile(root, [(0, operating)])
    reads_by_pt = results['temperature_phases'][0]['reads_by_pt_c']
    _expect(sum(reads for pt, reads in reads_by_pt.items() if pt not in (initial, operating)), 0,
            'NAND reads from pages programmed outside the two configured temperatures')
    samples = []
    for node in root.findall('./SSDDevice/Valid_Page_Temperature/Sample'):
        time, valid, cross = [int(node.get(tag)) for tag in ('Time_ns', 'Valid_Pages', 'Cross_Temperature_Valid_Pages')]
        if not 0 <= cross <= valid or (initial == operating and cross != 0):
            raise ValueError(f'Invalid cross-temperature page counts at {time} ns')
        if samples and (time <= samples[-1]['time_ns'] or cross > samples[-1]['cross_temperature_valid_pages']):
            raise ValueError(f'Invalid progression of cross-temperature pages at {time} ns')
        samples.append(dict(time_ns=time, valid_pages=valid, cross_temperature_valid_pages=cross,
                            cross_temperature_valid_page_ratio=cross / valid if valid else None))
    if not samples:
        raise ValueError('Missing physical valid-page temperature samples')
    _expect(samples[0]['time_ns'], 0, 'first valid-page sample time')
    _expect(samples[0]['valid_pages'], initial_valid, 'preconditioned programmed valid pages')
    _expect(samples[0]['cross_temperature_valid_pages'], initial_valid if initial != operating else 0,
            'preconditioned cross-temperature valid pages')
    return dict(initial_temperature_c=initial, operating_temperature_c=operating,
                valid_page_temperature_samples=samples, **results)


@lru_cache(maxsize=16)
def _fixed_pe_fingerprint(cycles, blocks):
    fingerprint = 14695981039346656037
    for byte in cycles.to_bytes(4, 'little') * blocks:
        fingerprint = ((fingerprint ^ byte) * 1099511628211) % (1 << 64)
    return str(fingerprint)


def _verify_xml(xml, device, meta, mode, config=None, temperature_profile=None):
    root = ET.parse(xml)
    flow = root.find('./Host/Host.IO_Flow')
    pacs = root.find('.//PACS')
    qstr = root.find('./SSDDevice/QSTR_MED')
    dlv = root.find('./SSDDevice/DLV')
    hsap = root.find('./SSDDevice/HsaP')
    lb = root.find('./SSDDevice/LB')
    ftl = root.find('./SSDDevice/SSDDevice.FTL')
    if flow is None or ftl is None or (pacs is not None) != (mode in PACS_POLICIES or mode == 'pacs-full'):
        raise ValueError('incomplete MQSim result XML')
    _expect(qstr is not None, mode == 'qstr-med', 'QSTR-MED policy report')
    _expect(dlv is not None, mode in DLV_POLICIES, 'DLV policy report')
    _expect(hsap is not None, mode == 'hsap', 'HsaP policy report')
    _expect(lb is not None, mode in LB_POLICIES, 'LB policy report')
    reads, writes = meta['reads'], meta['writes']
    for tag, count in [('Sys_Total_Generate_Requests', reads + writes),
                       ('Sys_Total_Serviced_Requests', reads + writes),
                       ('Total_Serviced_Read_Requests', reads),
                       ('Total_Serviced_Write_Requests', writes)]:
        _expect(int(flow.findtext(tag)), count, tag)
    use_average = mode in ('pacs-avg', 'lb-avg')
    lb_uses_latency = mode in LB_POLICIES and mode != 'lb'
    latency_source = 'AVERAGE' if use_average else 'CONFIGURED'
    read_mean = program_mean = None
    if pacs is not None:
        _expect(pacs.findtext('Program_Latency_Source'), latency_source, 'PACS program latency')
        if mode in PACS_POLICIES or pacs.find('Policy') is not None:
            label = 'PACS-Full' if mode == 'pacs-full' else PACS_POLICIES[mode]
            _expect(pacs.findtext('Policy'), label, 'PACS policy')
            _expect(pacs.findtext('Read_Latency_Source'), latency_source, 'PACS read latency')
        _expect(pacs.findtext('Outstanding_Programs_At_End'), '0', 'pending NAND programs')
    if lb_uses_latency:
        _expect(lb.findtext('Program_Latency_Source'), latency_source, 'LB program latency')
        # Older LB-Fine archives only reported the program latency source.
        if use_average or lb.find('Read_Latency_Source') is not None:
            _expect(lb.findtext('Read_Latency_Source'), latency_source, 'LB read latency')
    timing_report = lb if lb_uses_latency else pacs
    if timing_report is not None:
        read_mean = timing_report.findtext('Average_Read_Latency_ns')
        program_mean = timing_report.findtext('Average_Program_Latency_ns')
    model = device.findtext('.//Media_Latency_Model')
    fixed_temperature = device.findtext('.//Temperature_Mode') == 'FIXED'
    temperatures = {}
    if model:
        _expect(root.findtext('./SSDDevice/Media_Latency_Model'), model, 'NAND media formula')
        if fixed_temperature:
            temperatures = _verify_fixed_temperature(root, device, int(ftl.get('Precondition_Initial_Valid_Pages')))
        elif temperature_profile is None:
            _expect(root.findtext('./SSDDevice/Read_Temperature_Condition'),
                    device.findtext('.//Read_Temperature_Condition'), 'NAND formula temperature')
        else:
            _expect(root.findtext('./SSDDevice/Temperature_Mode'), 'DYNAMIC', 'NAND temperature mode')
            with temperature_profile.open(newline='') as file:
                expected = [(int(row['Time_ns']), int(row['Temperature_C'])) for row in csv.DictReader(file)]
            temperatures = _verify_temperature_profile(root, expected)
    averages = {}
    if use_average or read_mean is not None:
        if read_mean is None or program_mean is None:
            raise ValueError(f'Missing fixed {mode} read or program latency')
        averages = dict(average_read_latency_ns=int(read_mean), average_program_latency_ns=int(program_mean))
        if model == PACS_EXACT_MODEL:
            _expect(averages, exact_average_latencies(coefficient_files(device, config)), f'fixed {mode} latencies')
    elif program_mean is not None:
        # Historical PACS-Full archives reported the initial P/E 300 program mean.
        if model == PACS_EXACT_MODEL:
            expected_mean = exact_program_mean(coefficient_files(device, config)[PROGRAM_COEFFICIENTS])
        elif model == B47R_DIRECT_MODEL:
            expected_mean = 1459571
        else:
            initial = device.findtext('.//Wordline_Program_Latencies_By_PE/Profile[@cycles="300"]')
            initial_values = list(map(int, initial.split()))
            expected_mean = sum(initial_values) // len(initial_values)
        _expect(int(program_mean), expected_mean, 'P/E 300 mean tPROG')

    def param(tag):
        return int(device.findtext('.//' + tag))

    planes = prod(param(tag) for tag in ('Flash_Channel_Count', 'Chip_No_Per_Channel',
                                         'Die_No_Per_Chip', 'Plane_No_Per_Die'))
    wear = root.find('./SSDDevice/Initial_Block_PE')
    if wear is None:
        raise ValueError('missing initial physical block P/E report')
    seed = int(wear.findtext('Seed'))
    _expect(seed, 321, 'initial block P/E seed')
    fingerprint = wear.findtext('Map_Fingerprint')
    if not fingerprint or not fingerprint.isdecimal() or int(fingerprint) >= 1 << 64:
        raise ValueError(f'invalid initial block P/E map fingerprint {fingerprint!r}')
    ranges = [{key.lower(): int(node.get(key)) for key in ('First', 'Last', 'Blocks')}
              for node in wear.findall('Range')]
    initial_block_pe = dict(seed=seed, map_fingerprint=fingerprint, ranges=ranges)
    blocks = planes * param('Block_No_Per_Plane')
    _expect(sum(r['blocks'] for r in ranges), blocks, 'initial P/E block count')
    fixed_pe = device.findtext('.//Initial_Block_PE_Cycles')
    if fixed_pe is None:
        starts = [0, 1000, 3000, 5000]
        _expect([r['first'] for r in ranges], starts, 'initial P/E ranges')
        _expect([r['last'] for r in ranges], [n - 1 for n in starts[1:] + [param('Block_PE_Cycles_Limit')]],
                'initial P/E range ends')
        # Independently regenerated with seed 321 in physical address order for these 22,992 blocks.
        _expect([r['blocks'] for r in ranges], [5761, 5789, 5723, 5719], 'seed 321 P/E range populations')
        _expect(fingerprint, '14088594684099395307', 'seed 321 initial physical block P/E map')
    else:
        cycles = int(fixed_pe)
        _expect(wear.findtext('Fixed_Cycles'), fixed_pe, 'uniform initial P/E cycles')
        _expect(ranges, [dict(first=cycles, last=cycles, blocks=blocks)], 'uniform physical block P/E')
        _expect(fingerprint, _fixed_pe_fingerprint(cycles, blocks), 'uniform physical block P/E map')
        initial_block_pe['fixed_cycles'] = cycles
    invalid = int(ftl.get('Precondition_Initial_Invalid_Pages'))
    occupancy = device.findtext('Preconditioning_Physical_Page_Occupancy_Percentage')
    pages_per_plane = param('Block_No_Per_Plane') * param('Page_No_Per_Block')
    if occupancy is None:
        _expect(invalid, planes * (pages_per_plane * param('Preconditioning_Invalid_Physical_Page_Percentage') // 100),
                'preconditioned invalid pages')
    else:
        valid = int(ftl.get('Precondition_Initial_Valid_Pages'))
        _expect(invalid + valid, planes * (pages_per_plane * int(occupancy) // 100), 'preconditioned physical occupancy')
        _expect(ftl.get('Reads_Mapped_On_Demand'), '0', 'reads whose LPA was omitted from preconditioning')
    transactions = int(root.findtext('.//SSDDevice.IO_Stream/Total_Write_Transactions'))
    _expect(transactions, meta['write_pages'], 'host write page transactions')
    policy = {}
    slacker = root.find('.//Slacker_WL')
    _expect(slacker is not None, mode == 'slacker-wl', 'Slacker-WL policy report')
    if slacker is not None:
        policy['slacker_wl'] = {key: int(slacker.findtext(key)) for key in
                                ('Reads', 'Writes', 'Positive_Slack', 'Read_Bypasses', 'Write_Bypasses', 'Spent_ns')}
    if pacs is not None:
        allocation = pacs.findtext('Write_Allocation_Mode')
        if allocation is not None:
            request_level = device.findtext('PACS_Request_Level_Enabled') == 'true'
            expected = ('REQUEST_LEVEL',) if request_level else ('PAGE_GREEDY', 'GLOBAL_PAGE_GREEDY')
            if allocation not in expected:
                raise ValueError(f'Unexpected PACS write allocation {allocation!r}, expected one of {expected}')
            policy['pacs_write_allocation'] = allocation
            # Older page-greedy archives did not report the cross-channel settings.
            if allocation == 'PAGE_GREEDY' and pacs.find('Cross_Channel_Enabled') is not None:
                enabled = device.findtext('PACS_Cross_Channel_Enabled', 'false')
                _expect(pacs.findtext('Cross_Channel_Enabled'), enabled, 'PACS cross-channel placement')
                policy['pacs_cross_channel_enabled'] = enabled == 'true'
                if enabled == 'true':
                    beta = float(device.findtext('PACS_Cross_Channel_Gain_Beta', '0.5'))
                    _expect(pacs.findtext('Gain_Beta'), f'{beta:.6f}', 'PACS cross-channel gain beta')
                    policy['pacs_cross_channel_gain_beta'] = beta
    if qstr is not None:
        source = 'PE_FORMULA' if device.findtext('.//Media_Latency_Model') else 'TABLE'
        _expect(qstr.findtext('Program_Latency_Source'), source, 'QSTR-MED block program latencies')
        tags = ('Profiled_Blocks', 'Fast_Superblocks', 'Slow_Superblocks', 'Fully_Allocated_Superblocks',
                'Cancelled_Superblocks', 'Local_Fallback_Allocations', 'Hamming_Distance_Checks',
                'Updated_Block_Signatures', 'Extra_Superblock_Program_Time_ns', 'Extra_Superblock_Erase_Time_ns')
        counters = {tag: int(qstr.findtext(tag)) for tag in tags}
        if (counters['Fully_Allocated_Superblocks'] + counters['Cancelled_Superblocks']
                > counters['Fast_Superblocks'] + counters['Slow_Superblocks']):
            raise ValueError('Invalid QSTR-MED superblock counts')
        policy['qstr_med'] = dict(counters, Program_Latency_Source=source)
    if dlv is not None:
        _expect(dlv.findtext('Load_Balancing', 'false'), str(mode == 'dlv-lb').lower(), 'DLV balancing report')
        _expect(dlv.findtext('GC_Only', 'false'), str(mode in ('dlv-gconly', 'dlv-lb')).lower(), 'DLV GC-only report')
        for name, expected in [('Read_Requests', reads), ('Write_Requests', writes), ('Strong_Block_Seed', seed),
                               ('Pending_Requests_At_End', 0), ('Outstanding_Pages_At_End', 0)]:
            _expect(int(dlv.findtext(name)), expected, f'DLV {name}')
        tags = ('Strong_Blocks', 'Reordered_Read_Requests', 'Reordered_Write_Requests', 'Deadline_FIFO_Dispatches',
                'Idle_Normal_Write_Requests', 'Planned_Fast_Pages', 'Fast_Program_Pages', 'Sensing_Read_Pages',
                'Aged_Read_Pages', 'SL_Table_Updates', 'SL_Table_Relaxations', 'Skipped_Sensing_Attempts')
        counters = {tag: int(dlv.findtext(tag)) for tag in tags}
        if mode == 'dlv-lb':
            for tag in ('Redirected_Write_Pages', 'Partial_Write_Batches'):
                counters[tag] = int(dlv.findtext(tag))
                if not 0 <= counters[tag] <= transactions:
                    raise ValueError(f'Invalid DLV {tag}')
        if not 0 <= counters['Fast_Program_Pages'] <= counters['Planned_Fast_Pages'] <= transactions:
            raise ValueError('Invalid DLV fast page counts')
        if dlv.findtext('HWS_Model') == 'PLANE_IDLET':
            for tag in ('Read_Queue_Wait_Total_ns', 'Write_Queue_Wait_Total_ns',
                        'All_Busy_Write_Dispatches', 'Fast_Pages_In_Writes_Over_Four_Pages'):
                counters[tag] = int(dlv.findtext(tag))
            if (counters['All_Busy_Write_Dispatches'] > writes or
                    counters['Fast_Pages_In_Writes_Over_Four_Pages'] > counters['Planned_Fast_Pages']):
                raise ValueError('Invalid HWS dispatch counters')
        if dlv.find('GC_Only') is not None:
            tags = ['Write_Wait_' + cause + '_ns' for cause in ('Eligible', 'LPA', 'GC', 'WL', 'Space')]
            for tag in [*tags, 'Writes_Dispatched_During_WL']:
                counters[tag] = int(dlv.findtext(tag))
            _expect(sum(counters[tag] for tag in tags), counters['Write_Queue_Wait_Total_ns'], 'DLV write wait accounting')
            if mode in ('dlv-gconly', 'dlv-lb'):
                _expect(counters['Write_Wait_WL_ns'], 0, 'DLV GC-only WL gate')
            else:
                _expect(counters['Writes_Dispatched_During_WL'], 0, 'DLV conservative WL gate')
        policy['dlv'] = counters
    if hsap is not None:
        for name, expected in [('Read_Requests', reads), ('Outstanding_Requests_At_End', 0)]:
            _expect(int(hsap.findtext(name)), expected, f'HsaP {name}')
        tags = ('HIL_Threshold', 'Rewrite_Min_ns', 'Rewrite_Max_ns', 'Weight_Updates', 'Light_CWDP_Writes',
                'Hybrid_Writes', 'PCWD_Writes', 'Aligned_Groups', 'Aligned_Pages', 'Multiplane_Reads',
                'Multiplane_Programs', 'Rewrite_Triggers', 'Rewrite_Read_Pages', 'Rewritten_Pages',
                'Pending_Rewrites_At_End')
        counters = {tag: int(hsap.findtext(tag)) for tag in tags}
        counters['CWDP_Weight'] = float(hsap.findtext('CWDP_Weight'))
        _expect(counters['Light_CWDP_Writes'] + counters['Hybrid_Writes'], writes, 'HsaP write requests')
        _expect(counters['Multiplane_Programs'], counters['Aligned_Groups'], 'HsaP aligned groups issued')
        _expect(counters['Aligned_Pages'], counters['Aligned_Groups'] * param('Plane_No_Per_Die'),
                'HsaP pages grouped at one offset')
        for name, command in [('Multiplane_Reads', 'Read'), ('Multiplane_Programs', 'Program')]:
            _expect(counters[name], int(ftl.get(f'Issued_Flash_Multiplane_{command}_CMD')),
                    f'HsaP NAND {command.lower()} commands')
        if (not 0 <= counters['PCWD_Writes'] <= counters['Hybrid_Writes']
                or not 0 <= counters['Aligned_Pages'] <= transactions
                or not 0 <= counters['Rewritten_Pages'] <= counters['Rewrite_Read_Pages']
                or not 0 <= counters['CWDP_Weight'] <= 1):
            raise ValueError('Invalid HsaP allocation or rewrite statistics')
        policy['hsap'] = counters
    if lb is not None:
        # Historical LB results predate the policy label.
        _expect(lb.findtext('Policy', 'LB'), LB_POLICIES[mode], 'LB policy')
        counters = {tag: int(lb.findtext(tag)) for tag in ('Write_Pages', 'Die_Redirections')}
        if not 0 <= counters['Die_Redirections'] <= counters['Write_Pages'] <= transactions:
            raise ValueError('Invalid LB placement counts')
        # Older result archives did not count the writable planes evaluated per page.
        if lb.find('Plane_Candidates_Evaluated') is not None:
            evaluated = int(lb.findtext('Plane_Candidates_Evaluated'))
            if not counters['Write_Pages'] <= evaluated <= planes * counters['Write_Pages']:
                raise ValueError(f'Invalid {mode} plane candidate count')
            counters['Plane_Candidates_Evaluated'] = evaluated
        if lb_uses_latency:
            counters['Longer_Queue_Selections'] = int(lb.findtext('Longer_Queue_Selections'))
            if not 0 <= counters['Longer_Queue_Selections'] <= counters['Write_Pages']:
                raise ValueError(f'Invalid {mode} longer queue count')
        decisions = lb.find('Decision_Stats')
        _expect(decisions is not None, device.findtext('LB_Decision_Stats', 'false').lower() == 'true',
                'LB decision statistics')
        if decisions is not None:
            # Earlier archives lack the load direction of WL-only changes.
            fields = LB_DECISION_FIELDS if decisions.find('WL_Strict_Override') is not None else LB_DECISION_FIELDS[:-len(WL_OVERRIDE_FIELDS)]
            counts = {key: int(decisions.findtext(key)) for key in fields}
            if 'WL_Strict_Override' in counts:
                if not (0 <= counts['WL_Strict_Override'] <= counts['WL_Higher_Load'] <= counts['Target_Higher_Load']
                        and counts['WL_Higher_Load'] + counts['WL_Lower_Load'] <= counts['Drop_Target_WL_Die_Changed']):
                    raise ValueError('Invalid WL load comparison')
            pages = counters['Write_Pages']
            changes = counts['Target_Plane_Only'] + counts['Target_Tied_Die'] + counts['Target_Higher_Load']
            if (not all(0 <= v <= pages for v in counts.values()) or changes > pages - counts['Single_Candidate']
                    or counts['Target_Tied_Die'] > counts['Min_Load_Tied_Dies']
                    or counts['Target_Higher_Load'] > pages - counts['All_Loads_Equal']
                    or counts['Drop_Target_WL_Die_Changed'] > counts['Drop_Target_WL_Changed']):
                raise ValueError('Inconsistent LB decision statistics')
            if mode == 'lb-avg':
                _expect(changes + counts['Drop_Target_WL_Changed'] + counts['Average_Changed']
                        + counts['Average_Load_Changed'], 0, 'LB-Avg constant target')
            policy['lb_decisions'] = counts
        if mode in LB_REMAINING_POLICIES:
            for tag in REMAINING_FIELDS:
                counters[tag] = int(lb.findtext(tag))
            if not (0 <= counters['Remaining_Changed_Selections'] <= counters['In_Flight_Candidates']
                    <= counters['Plane_Candidates_Evaluated']
                    and counters['Remaining_Changed_Selections'] <= counters['Write_Pages']):
                raise ValueError('Invalid LB-Fine-Space-R remaining time counts')
        if mode in LB_BEAM_POLICIES:
            counters.update({tag: int(lb.findtext(tag)) for tag in BEAM_FIELDS})
            _expect(counters['Beam_Width'], int(device.findtext('LB_Beam_Width', '4')), 'Beam width')
            if not (counters['Beam_Width'] > 0
                    and 0 <= counters['Beam_Committed_Requests'] <= counters['Beam_Planned_Requests'] <= counters['Beam_Requests']
                    and 0 <= counters['Beam_Changed_Selections'] <= counters['Beam_Pages'] <= counters['Write_Pages']
                    and 2 * counters['Beam_Committed_Requests'] <= counters['Beam_Pages'] <= counters['Beam_Expansions']):
                raise ValueError('Invalid LB-Fine-Space-Req search counts')
            report = root.find('./SSDDevice/Workload_Intensity/Read_Performance')
            if report is not None:
                total, collisions = (int(report.findtext(tag)) for tag in READ_CONFLICT_FIELDS[:2])
                if not 0 <= collisions <= total <= reads:
                    raise ValueError('Invalid multipage NAND read collision counts')
                percent = 100 * collisions / total if total else None
                policy['read_conflicts'] = dict(zip(READ_CONFLICT_FIELDS, (total, collisions, percent)))
        if mode in LB_RA_POLICIES:
            counters['Read_Alpha'] = float(lb.findtext('Read_Alpha'))
            _expect(counters['Read_Alpha'], float(device.findtext('LB_Read_Alpha', '1')), 'Read weight')
            for tag in RA_FIELDS[1:]:
                # Original RA archives predate pair counters.
                if tag == 'Planned_Read_Conflict_Pairs' and mode == 'lb-fine-space-req-ra' and lb.find(tag) is None:
                    continue
                counters[tag] = int(lb.findtext(tag))
            if not (counters['Future_Mean_Read_ns'] > 0 and
                    counters['Beam_Planned_Requests'] <= counters['Planned_Read_Peak_Sum'] <= transactions):
                raise ValueError('Invalid future read estimates')
            if 'Planned_Read_Conflict_Pairs' in counters:
                # Each plan's busiest die alone contributes at least peak - 1 pairs.
                minimum = counters['Planned_Read_Peak_Sum'] - counters['Beam_Planned_Requests']
                if not minimum <= counters['Planned_Read_Conflict_Pairs'] <= transactions * (transactions - 1) // 2:
                    raise ValueError('Invalid planned read conflict pairs')
        if mode == 'lb-fine-space-req-ra-v3':
            counters.update({tag: int(lb.findtext(tag)) for tag in RA_GROUP_FIELDS})
            _expect(counters['Read_Group_Pages'], 8, 'Logical read group size')
            singles = counters['Single_Page_Selections']
            if not (0 <= singles <= counters['Write_Pages'] - counters['Beam_Pages']
                    and 0 <= counters['Single_Page_Group_Conflict_Pairs'] <= 7 * singles
                    and 0 <= counters['Planned_Group_Conflict_Pairs'] <= 7 * (transactions - singles)):
                raise ValueError('Invalid V3 logical group conflict counts')
        policy['lb'] = counters
    if pacs is not None or lb is not None:
        family = 'PACS' if pacs is not None else 'LB'
        report = pacs if pacs is not None else lb
        use_space = mode in LB_SPACE_POLICIES or mode == 'pacs-fine-space'
        if use_space:
            if pacs is not None:
                _expect(policy.get('pacs_write_allocation'), 'PAGE_GREEDY', 'PACS-Fine-Space allocation')
                counters = {tag: int(pacs.findtext(tag)) for tag in
                            ('Ranked_Write_Allocations', 'Redirected_Write_Allocations', 'Plane_Candidates_Evaluated')}
                counters['Write_Pages'] = counters['Ranked_Write_Allocations']
                if not (0 <= counters['Redirected_Write_Allocations'] <= counters['Write_Pages'] <= transactions
                        and counters['Write_Pages'] <= counters['Plane_Candidates_Evaluated'] <= planes * counters['Write_Pages']):
                    raise ValueError('Invalid PACS-Fine-Space placement counts')
                policy['pacs'] = counters
            for tag in ('Space_Safe_Blocks', 'GC_Trigger_Blocks', 'Space_Mean_Program_ns',
                        'Under_Threshold_Candidates', 'Space_Changed_Selections'):
                counters[tag] = int(report.findtext(tag))
            counters['Space_Lambda'] = float(report.findtext('Space_Lambda'))
            _expect(counters['Space_Lambda'], float(device.findtext(f'{family}_Space_Lambda', '1')), f'{family} space weight')
            _expect(counters['Space_Safe_Blocks'], int(device.findtext(f'{family}_Space_Safe_Blocks', '100')), f'{family} safe blocks')
            if model == PACS_EXACT_MODEL:
                mean = exact_average_latencies(coefficient_files(device, config))['average_program_latency_ns']
                _expect(counters['Space_Mean_Program_ns'], mean, f'{family} space mean program time')
            under, changed = counters['Under_Threshold_Candidates'], counters['Space_Changed_Selections']
            if not (0 < counters['GC_Trigger_Blocks'] < counters['Space_Safe_Blocks'] <= param('Block_No_Per_Plane')
                    and 0 <= changed <= under <= counters['Plane_Candidates_Evaluated']
                    and changed <= counters['Write_Pages'] and (counters['Space_Lambda'] or not changed)):
                raise ValueError(f'Invalid {mode} report')
        plane_nodes = root.findall(f'./SSDDevice/{family}_Plane_Stats/Plane')
        if plane_nodes or use_space:
            _expect(len(plane_nodes), planes, f'{family} plane count')
            stats = [{k: float(v) if k == 'Average_Free_Block_Count' else int(v)
                      for k, v in node.attrib.items()} for node in plane_nodes]
            addresses = {(s['Channel'], s['Chip'], s['Die'], s['Plane']) for s in stats}
            _expect(len(addresses), planes, f'distinct {family} planes')
            _expect(sum(s['Host_Write_Pages'] for s in stats), transactions, f'{family} plane host writes')
            _expect(sum(s['GC_Count'] for s in stats), int(ftl.get('Total_GC_Executions')), f'{family} plane GC count')
            for s in stats:
                if not 0 <= s['Min_Free_Block_Count'] <= min(s['Free_Block_Count'], s['Average_Free_Block_Count']):
                    raise ValueError(f'Invalid {family} plane free-block minimum')
            moved = sum(s['GC_Moved_Pages'] for s in stats)
            _expect(moved, int(ftl.get('Total_GC_Moved_Pages')), f'{family} plane GC page movements')
            deferred = sum(s['Deferred_WL_Moved_Pages'] for s in stats)
            if not 0 <= deferred <= int(ftl.get('Total_WL_Moved_Pages')):
                raise ValueError('Invalid delayed wear-leveling page movements')
            gc_count = int(ftl.get('Total_GC_Executions'))
            squares = sum(s['Host_Write_Pages'] ** 2 for s in stats)
            policy[family.lower() + '_planes'] = stats
            policy.update(plane_write_jfi=transactions ** 2 / (planes * squares) if squares else None,
                          gc_moved_pages=moved, deferred_wl_moved_pages=deferred,
                          gc_moved_pages_per_gc=moved / gc_count if gc_count else None,
                          gc_moved_pages_per_host_write=moved / transactions if transactions else None)
    gc = int(ftl.get('Total_GC_Executions'))
    return {
        'requests_completed': reads + writes, 'reads': reads, 'writes': writes,
        'host_write_page_transactions': transactions, 'gc_executions': gc,
        'initial_invalid_pages': invalid,
        'program_latency_source': latency_source if timing_report is not None else None,
        'initial_block_pe': initial_block_pe, **averages, **temperatures, **policy,
    }, int(flow.findtext('Total_Device_Response_Time'))


def run_case(*, trace, name, mode, condition, factor, config, workload, simulator,
             trace_tool, meta, output, scratch, memory_samples=False, timeout_seconds=None):
    """Return the verified metrics. output is dedicated to this run; scratch is shared."""
    if mode not in REPLAY_POLICIES:
        raise ValueError(f'unknown policy {mode}')
    trace, config, workload, simulator, trace_tool = (
        Path(path).resolve(strict=True) for path in (trace, config, workload, simulator, trace_tool))
    output = Path(output)
    output.mkdir(parents=True, exist_ok=True)
    device = ET.parse(config).find('.//Device_Parameter_Set')
    model = device.findtext('.//Media_Latency_Model')
    identity = {'trace': name, 'mode': mode, 'temperature_condition': condition, 'factor': factor,
                'input_sha256': meta['sha256'], 'config_sha256': _fingerprint(config),
                'simulator_sha256': _fingerprint(simulator), 'workload_template_sha256': _fingerprint(workload),
                'trace_tool_sha256': _fingerprint(trace_tool)}
    if model == PACS_EXACT_MODEL:
        identity['coefficients_sha256'] = {tag: _fingerprint(path) for tag, path in coefficient_files(device, config).items()}
    temperature_profile = None
    temperature_mode = device.findtext('.//Temperature_Mode')
    if temperature_mode == 'DYNAMIC':
        temperature_profile = (config.parent / device.findtext('.//Temperature_Profile_File')).resolve(strict=True)
        identity['temperature_profile_sha256'] = _fingerprint(temperature_profile)
    metrics_path, archive = output / 'metrics.json', output / 'result.xml.gz'
    if metrics_path.is_file():
        prior = json.loads(metrics_path.read_text())
        for key, value in identity.items():
            _expect(prior.get(key), value, f'existing run {output}, {key}')
        if archive.is_file() and prior.get('result_xml_sha256') == _sha256(archive):
            return prior

    if temperature_mode == 'FIXED':
        initial, operating, cycles = (device.findtext('.//' + tag) for tag in
                                      ('Initial_Temperature', 'Operating_Temperature', 'Initial_Block_PE_Cycles'))
        expected_condition = f'PT{initial}_RT{operating}'
        if cycles is not None:
            expected_condition += f'_PE{cycles}'
        _expect(expected_condition, condition, 'fixed temperature pair and initial P/E')
    elif temperature_profile is None:
        _expect(device.findtext('.//Read_Temperature_Condition'), condition, 'selected temperature')
    _expect(device.findtext('Seed'), '321', 'device seed')
    if device.find('.//Initial_Block_PE_Cycles') is None:
        _expect(device.findtext('.//Initial_Block_PE_Range_Starts', '').split(),
                ['0', '1000', '3000', '5000'], 'initial P/E range starts')
    average_flag = device.findtext(AVERAGE_LATENCY_FLAG, device.findtext('PACS_Use_Average_Program_Latency'))
    _expect(device.findtext('Slacker_WL_Enabled', 'false'), str(mode == 'slacker-wl').lower(), 'Slacker-WL configuration')
    _expect(device.findtext('QSTR_MED_Enabled', 'false'), str(mode == 'qstr-med').lower(), 'QSTR-MED configuration')
    _expect(device.findtext('DLV_Enabled', 'false'), str(mode in DLV_POLICIES).lower(), 'DLV configuration')
    _expect(device.findtext('DLV_Load_Balancing', 'false'), str(mode == 'dlv-lb').lower(), 'DLV balancing configuration')
    _expect(device.findtext('DLV_GC_Only', 'false'), str(mode in ('dlv-gconly', 'dlv-lb')).lower(), 'DLV GC-only configuration')
    _expect(device.findtext('HsaP_Enabled', 'false'), str(mode == 'hsap').lower(), 'HsaP configuration')
    _expect(device.findtext('LB_Enabled', 'false'), str(mode in LB_POLICIES).lower(), 'LB configuration')
    _expect(device.findtext('LB_Avg_Enabled', 'false'), str(mode == 'lb-avg').lower(), 'LB-Avg configuration')
    _expect(device.findtext('LB_Fine_Enabled', 'false'), str(mode == 'lb-fine' or mode in LB_SPACE_POLICIES).lower(), 'LB-Fine configuration')
    _expect(device.findtext('LB_Fine_Space_Enabled', 'false'), str(mode in LB_SPACE_POLICIES).lower(),
            'LB-Fine-Space configuration')
    _expect(device.findtext('LB_Fine_Space_R_Enabled', 'false'), str(mode in LB_REMAINING_POLICIES).lower(),
            'LB-Fine-Space-R configuration')
    _expect(device.findtext('LB_Fine_Space_Req_Enabled', 'false'), str(mode in LB_BEAM_POLICIES).lower(),
            'LB-Fine-Space-Req configuration')
    _expect(device.findtext('LB_Fine_Space_Req_RA_Enabled', 'false'), str(mode in LB_RA_POLICIES).lower(),
            'LB-Fine-Space-Req-RA configuration')
    _expect(device.findtext('LB_Fine_Space_Req_RA_V2_Enabled', 'false'), str(mode == 'lb-fine-space-req-ra-v2').lower(),
            'LB-Fine-Space-Req-RA-V2 configuration')
    _expect(device.findtext('LB_Fine_Space_Req_RA_V3_Enabled', 'false'), str(mode == 'lb-fine-space-req-ra-v3').lower(),
            'LB-Fine-Space-Req-RA-V3 configuration')
    _expect(device.findtext('PACS_Fine_Space_Enabled', 'false'), str(mode == 'pacs-fine-space').lower(),
            'PACS-Fine-Space configuration')
    if mode not in PACS_POLICIES:
        _expect(device.findtext('PACS_Enabled'), 'false', f'{mode} configuration')
    else:
        _expect(average_flag, 'true' if mode == 'pacs-avg' else 'false', 'PACS configuration')
    timings = device.findall('.//Wordline_Program_Latencies_By_PE/Profile')
    if model:
        if model not in (PACS_EXACT_MODEL, B47R_DIRECT_MODEL):
            raise ValueError(f'Unknown NAND media formula {model}')
        _expect(timings, [], 'no program latency table')
    else:
        _expect(sorted(int(p.get('cycles')) for p in timings), [300, 1000, 3000, 5000], 'program P/E')
    started = time.monotonic()
    with tempfile.TemporaryDirectory(prefix='replay-', dir=scratch) as tmp, ExitStack() as sample_files:
        work = Path(tmp)
        # MQSim names sample files and its XML after the basename in the workload.
        stem = trace.stem
        samples = work / stem
        samples.mkdir()
        for index in (0, 3):
            (samples / f'{stem}_latency_{index}.csv').symlink_to('/dev/null')
        descriptors = {}
        if memory_samples and hasattr(os, 'memfd_create'):
            # Keep the complete latency samples for exact quantiles without filling scratch during parallel runs.
            for index in (1, 2):
                sample_name = f'{stem}_latency_{index}.csv'
                descriptor = os.memfd_create(sample_name)
                sample_files.callback(os.close, descriptor)
                descriptors[index] = descriptor
                (samples / sample_name).symlink_to(f'/proc/self/fd/{descriptor}')
        replay = ET.parse(workload)
        replay.find('.//File_Path').text = str(trace)
        replay.write(work / 'workload.xml', encoding='utf-8')
        log_path = output / 'run.log'
        with log_path.open('w') as log:
            timeout = None if timeout_seconds is None else max(0, timeout_seconds - (time.monotonic() - started))
            result = subprocess.run([str(simulator), '-i', str(config), '-w', 'workload.xml'],
                                    timeout=timeout,
                                    cwd=work, stdin=subprocess.DEVNULL,
                                    stdout=log, stderr=subprocess.STDOUT, pass_fds=tuple(descriptors.values()))
        lines = log_path.read_text(errors='replace')
        if result.returncode:
            raise RuntimeError(f'MQSim exited {result.returncode}; see {log_path}\n{lines[-1200:]}')
        if temperature_mode == 'FIXED':
            timing_messages = [f'Using {model} formula with fixed operating temperature {operating}']
        elif temperature_profile is not None:
            timing_messages = [f'Using {model} formula with dynamic temperature']
        elif model:
            timing_messages = [f'Using {model} formula at {condition}']
        else:
            timing_messages = ['Using program latencies for 178 wordlines',
                               'Using 4 wordline program latency profiles by block erase count',
                               f'Using {condition} wordline read latencies at 4 P/E levels (LP/MP/UP)']
        for message in ['Simulation complete', 'Initialized block P/E with seed 321', *timing_messages]:
            if message not in lines:
                raise ValueError(f'{log_path} does not contain {message!r}')
        set_count, relay = device.findtext('Set_count'), replay.findtext('.//Relay_Count')
        xml = work / f'w_{stem}_setsize{set_count}_reply_{relay}.xml'
        counters, total_latency = _verify_xml(xml, device, meta, mode, config, temperature_profile)
        read_sum, read = _samples(trace_tool, samples / f'{stem}_latency_1.csv', meta['reads'], descriptors.get(1))
        write_sum, write = _samples(trace_tool, samples / f'{stem}_latency_2.csv', meta['writes'], descriptors.get(2))
        _expect((read_sum + write_sum) % (1 << 64), total_latency, 'sum of XML and sampled latencies')

        temp_archive = output / 'result.xml.gz.tmp'
        with xml.open('rb') as src, gzip.open(temp_archive, 'wb', compresslevel=3) as dest:
            shutil.copyfileobj(src, dest)
        temp_archive.replace(archive)
    record = {**identity, **counters, 'latency_sum_ns': {'read': read_sum, 'write': write_sum},
              'latency': {'average_write_latency_ms': write[0], 'p99_write_latency_ms': write[1],
                          'p999_write_latency_ms': write[2], 'average_read_latency_ms': read[0],
                          'read_p99_latency_ms': read[1], 'read_p999_latency_ms': read[2]},
              'result_xml': archive.name, 'result_xml_sha256': _sha256(archive),
              'elapsed_seconds': round(time.monotonic() - started, 3)}
    if model:
        record['media_latency_model'] = model
    tmp_metrics = metrics_path.with_suffix('.json.tmp')
    tmp_metrics.write_text(json.dumps(record, ensure_ascii=False, indent=2, allow_nan=False) + '\n')
    tmp_metrics.replace(metrics_path)
    return record
