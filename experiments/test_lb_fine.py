"""Exercise the LB modes with synthetic WL178 workloads after building MQSim."""
import hashlib
import random
from pathlib import Path
import tempfile
import unittest
import xml.etree.ElementTree as ET

from wl178_replay_case import run_case
from wl178_replay_inputs import snapshot_configs


class LoadBalancingTest(unittest.TestCase):
    def test_plane_gc_migrations(self):
        # Random victims include partially valid blocks even with the invalid-page prefill.
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            mode, condition = 'lb-fine-space', 'PT0_RT0'
            snapshot_configs(root, [condition], fixed_temperature=True, modes=[mode])
            config = root / 'config'
            tree = ET.parse(config / condition / (mode + '.xml'))
            tree.find('.//GC_Block_Selection_Policy').text = 'RANDOM_P'
            tree.find('.//Static_Wearleveling_Enabled').text = 'false'
            tree.find('.//Preconditioning_Physical_Page_Occupancy_Percentage').text = '94'
            xml = config / condition / 'migration.xml'
            tree.write(xml)
            trace = root / 'migration.csv'
            rng = random.Random(9)
            writes = 65536
            with trace.open('w') as stream:
                for i in range(writes):
                    stream.write(f'{1 + i * 1000} 0 {rng.randrange(22000) * 256} 256 0\n')
            meta = dict(sha256=hashlib.sha256(trace.read_bytes()).hexdigest(),
                        reads=0, writes=writes, write_pages=writes * 8)
            data = run_case(trace=trace, name=trace.stem, mode=mode, condition=condition, factor='1',
                            config=xml, workload=config / 'workload.xml', simulator=config / 'MQSim',
                            trace_tool=config / 'trace_tools', meta=meta, output=root / mode, scratch=root)
            self.assertGreater(data['gc_moved_pages'], 0)
            self.assertEqual(data['deferred_wl_moved_pages'], 0)
            self.assertEqual(data['gc_moved_pages_per_gc'], data['gc_moved_pages'] / data['gc_executions'])
            self.assertEqual(data['gc_moved_pages_per_host_write'], data['gc_moved_pages'] / (writes * 8))

    def test_request_beam(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            mode, condition = 'lb-fine-space-req', 'PT0_RT0'
            ra = 'lb-fine-space-req-ra'
            v2 = 'lb-fine-space-req-ra-v2'
            snapshot_configs(root, [condition], fixed_temperature=True, modes=[mode, ra, v2, 'lb-fine-space-r'])
            config = root / 'config'
            self.assertEqual(ET.parse(config / condition / (mode + '.xml')).findtext('.//LB_Beam_Width'), '4')
            self.assertEqual(float(ET.parse(config / condition / (ra + '.xml')).findtext('.//LB_Read_Alpha')), 1)

            def replay(pages, width=4, stats=True, policy=mode, isolated_rate=None, alpha=None):
                tree = ET.parse(config / condition / (policy + '.xml'))
                if isolated_rate is not None:
                    tree.find('.//Channel_Transfer_Rate').text = str(isolated_rate)
                tree.find('.//Preconditioning_Physical_Page_Occupancy_Percentage').text = '94'
                if policy in (ra, v2):
                    node = tree.find('.//LB_Read_Alpha')
                    if alpha is None:
                        tree.find('.//Device_Parameter_Set').remove(node)
                    else:
                        node.text = str(alpha)
                if policy in (mode, ra, v2):
                    node = tree.find('.//LB_Beam_Width')
                    if width is None:
                        tree.find('.//Device_Parameter_Set').remove(node)
                    else:
                        node.text = str(width)
                if not stats:
                    tree.find('.//Workload_Intensity_Stats_Enabled').text = 'false'
                xml = config / condition / f'{policy}-{pages}-{width}-{stats}-{isolated_rate}-{alpha}.xml'
                tree.write(xml)
                trace = root / f'beam-{pages}.csv'
                count = 2048
                sectors = 32 * pages
                gap = 100_000_000 if isolated_rate is not None else 1
                trace.write_text(''.join(f'{i * gap + 1} 0 {i * sectors} {sectors} 0\n' for i in range(count)))
                meta = dict(sha256=hashlib.sha256(trace.read_bytes()).hexdigest(),
                            reads=0, writes=count, write_pages=pages * count)
                return run_case(trace=trace, name=trace.stem, mode=policy, condition=condition, factor='1',
                                config=xml, workload=config / 'workload.xml', simulator=config / 'MQSim',
                                trace_tool=config / 'trace_tools', meta=meta, output=root / xml.stem, scratch=root)

            single = replay(1)
            reference = replay(1, policy='lb-fine-space-r')
            self.assertEqual(single['lb']['Beam_Requests'], 0)
            self.assertEqual(single['lb']['Beam_Expansions'], 0)
            for key in ('latency_sum_ns', 'lb_planes'):
                self.assertEqual(single[key], reference[key])

            # Isolate requests so the PHY rate can change actual latency without
            # changing the queued or in-flight workload seen by the next search.
            slow, fast = (replay(8, isolated_rate=rate) for rate in (50, 400))
            self.assertNotEqual(slow['latency_sum_ns'], fast['latency_sum_ns'])
            self.assertEqual(slow['lb']['In_Flight_Candidates'], 0)
            self.assertEqual(slow['lb'], fast['lb'])
            # Time-weighted free-block averages can change with the actual latency.
            def placements(result):
                return {(p['Channel'], p['Chip'], p['Die'], p['Plane']): p['Host_Write_Pages']
                        for p in result['lb_planes']}

            self.assertEqual(placements(slow), placements(fast))

            # On 16 writable planes each request grows from one root to W prefixes.
            # Speculative visits must never inflate the published per-page counters.
            default = replay(8)
            zero = replay(8, policy=ra, alpha=0)
            for key in ('latency_sum_ns', 'lb_planes', 'gc_executions'):
                self.assertEqual(default[key], zero[key])
            for key, value in default['lb'].items():
                self.assertEqual(zero['lb'][key], value)
            aware = replay(8, policy=ra)
            self.assertEqual(aware['lb']['Read_Alpha'], 1)
            self.assertEqual(aware['lb']['Future_Mean_Read_ns'], 85000)
            self.assertIsNone(aware['read_conflicts']['Multipage_Read_Die_Collision_Percent'])
            self.assertNotEqual(placements(aware), placements(zero))

            # With width 1, a final-only reranker cannot undo early collisions.
            # A dominant read weight should place each of eight pages on a different die.
            spread = replay(8, width=1, policy=ra, alpha=1000000)
            self.assertEqual(spread['lb']['Planned_Read_Peak_Sum'], 2048)
            self.assertEqual(spread['lb']['Beam_Committed_Requests'], 2048)
            self.assertGreater(zero['lb']['Planned_Read_Peak_Sum'], 2048)
            # Pair scoring changes pruning, but alpha=0 must preserve the Req path
            # and still measure the same layout as RA with its weight disabled.
            inactive = replay(8, policy=v2, alpha=0)
            for key in ('lb', 'latency_sum_ns', 'lb_planes', 'gc_executions'):
                self.assertEqual(inactive[key], zero[key])
            # Ten pages on eight dies can have peak 2 with either 2 or more
            # pairs. The two policies distinguish these layouts differently.
            peak_only = replay(10, policy=ra)['lb']
            pairs = replay(10, policy=v2)['lb']
            self.assertEqual(pairs['Read_Alpha'], 1)
            self.assertEqual(pairs['Beam_Expansions'], peak_only['Beam_Expansions'])
            self.assertEqual(pairs['Planned_Read_Peak_Sum'], peak_only['Planned_Read_Peak_Sum'])
            self.assertLess(pairs['Planned_Read_Conflict_Pairs'], peak_only['Planned_Read_Conflict_Pairs'])
            # At width 1 a large weight forces a balanced prefix at each depth.
            # With 24 pages, each of 8 dies contributes C(3,2)=3 pairs.
            for pages, peak, conflicts in ((8, 1, 0), (24, 3, 24)):
                balanced = replay(pages, width=1, policy=v2, alpha=1000000)['lb']
                self.assertEqual(balanced['Beam_Committed_Requests'], 2048)
                self.assertEqual(balanced['Planned_Read_Peak_Sum'], 2048 * peak)
                self.assertEqual(balanced['Planned_Read_Conflict_Pairs'], 2048 * conflicts)
            implicit = replay(8, width=None, stats=False)
            for key in ('lb', 'latency_sum_ns', 'lb_planes'):
                self.assertEqual(default[key], implicit[key])
            self.assertGreater(default['lb']['Beam_Changed_Selections'], 0)
            self.assertGreater(default['lb']['In_Flight_Candidates'], 0)
            greedy = replay(8, 1)
            self.assertNotEqual(greedy['lb_planes'], default['lb_planes'])
            for width, result in ((1, greedy), (4, default), (6, replay(8, 6))):
                counters = result['lb']
                self.assertEqual(counters['Beam_Width'], width)
                self.assertEqual(counters['Beam_Requests'], 2048)
                self.assertEqual(counters['Beam_Committed_Requests'], 2048)
                self.assertEqual(counters['Beam_Pages'], 2048 * 8)
                self.assertEqual(counters['Beam_Expansions'], 2048 * 16 * (1 + 7 * width))
                self.assertEqual(counters['Under_Threshold_Candidates'], 2048 * 8 * 16)
                self.assertEqual(counters['Plane_Candidates_Evaluated'], 2048 * 8 * 16)

    def test_logical_read_groups(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            v2, v3 = 'lb-fine-space-req-ra-v2', 'lb-fine-space-req-ra-v3'
            condition = 'PT0_RT0'
            snapshot_configs(root, [condition], fixed_temperature=True, modes=[v2, v3])
            config = root / 'config'
            # Build one group via single writes and another via two requests.
            # Read both back, overwrite both in a single request, then read again.
            count = 128
            events = []
            for i in range(count):
                base = i * 16
                events.extend((base + k, 1, 0) for k in range(8))
                events.extend([(base + 8, 3, 0), (base + 11, 5, 0),
                               (base, 8, 1), (base + 8, 8, 1), (base, 16, 0),
                               (base, 8, 1), (base + 8, 8, 1)])
            trace = root / 'groups.csv'
            trace.write_text(''.join(f'{i * 100_000_000 + 1} 0 {lpa * 32} {pages * 32} {read}\n'
                                     for i, (lpa, pages, read) in enumerate(events)))
            meta = dict(sha256=hashlib.sha256(trace.read_bytes()).hexdigest(),
                        reads=4 * count, writes=11 * count, write_pages=32 * count)

            def replay(mode, alpha):
                tree = ET.parse(config / condition / (mode + '.xml'))
                tree.find('.//LB_Read_Alpha').text = str(alpha)
                xml = config / condition / f'{mode}-{alpha}.xml'
                tree.write(xml)
                return run_case(trace=trace, name=trace.stem, mode=mode, condition=condition, factor='1',
                                config=xml, workload=config / 'workload.xml', simulator=config / 'MQSim',
                                trace_tool=config / 'trace_tools', meta=meta, output=root / xml.stem, scratch=root)

            baseline, disabled = replay(v2, 0), replay(v3, 0)
            for key in ('latency_sum_ns', 'lb_planes', 'read_conflicts', 'gc_executions'):
                self.assertEqual(disabled[key], baseline[key])
            self.assertGreater(disabled['lb']['Single_Page_Group_Conflict_Pairs'], 0)
            self.assertGreater(disabled['lb']['Planned_Group_Conflict_Pairs'], 0)
            result = replay(v3, 1000000)
            stats = result['lb']
            self.assertEqual(stats['Read_Group_Pages'], 8)
            self.assertEqual(stats['Single_Page_Selections'], 8 * count)
            self.assertEqual(stats['Single_Page_Group_Conflict_Pairs'], 0)
            self.assertEqual(stats['Beam_Committed_Requests'], 3 * count)
            self.assertEqual(stats['Planned_Group_Conflict_Pairs'], 0)
            # The 16-page requests still have eight *request-level* pairs each.
            self.assertEqual(stats['Planned_Read_Conflict_Pairs'], 8 * count)
            self.assertEqual(result['read_conflicts']['Multipage_NAND_Read_Requests'], 4 * count)
            self.assertEqual(result['read_conflicts']['Multipage_Requests_With_Die_Collision'], 0)

    def test_media_time_can_outweigh_queue_length(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            condition = 'PT0_RT0'
            snapshot_configs(root, [condition], fixed_temperature=True, modes=['lb', 'lb-avg', 'lb-fine', 'lb-fine-space', 'lb-fine-space-r', 'pacs-avg'])
            config = root / 'config'

            def replay(mode, stats=True, read_sectors=256, pressure=False, weight=None, gap_ns=1, decisions=False):
                # Eight-page writes span all dies. One-page reads concentrate work on one die.
                count = 3072 if pressure else 192
                trace = root / f'burst{read_sectors}-{count}-{gap_ns}.csv'
                trace.write_text(''.join(
                    f'{i * gap_ns + 1} 0 {i * 256} {read_sectors if i % 3 == 0 else 256} {int(i % 3 == 0)}\n'
                    for i in range(count)))
                meta = dict(sha256=hashlib.sha256(trace.read_bytes()).hexdigest(),
                            reads=count // 3, writes=2 * count // 3, write_pages=16 * count // 3)
                xml = config / condition / (mode + '.xml')
                if not stats or pressure or weight is not None or decisions:
                    tree = ET.parse(xml)
                    if not stats:
                        tree.find('.//Workload_Intensity_Stats_Enabled').text = 'false'
                    if decisions:
                        ET.SubElement(tree.find('.//Device_Parameter_Set'), 'LB_Decision_Stats').text = 'true'
                    if pressure:
                        tree.find('.//Preconditioning_Physical_Page_Occupancy_Percentage').text = '94'
                    if weight is not None:
                        tree.find('.//LB_Space_Lambda').text = str(weight)
                    xml = xml.with_name(f'{mode}-{stats}-{pressure}-{weight}-{decisions}.xml')
                    tree.write(xml)
                return run_case(trace=trace, name=trace.stem, mode=mode, condition=condition, factor='1',
                                config=xml, workload=config / 'workload.xml', simulator=config / 'MQSim',
                                trace_tool=config / 'trace_tools', meta=meta, output=root / trace.stem / xml.stem,
                                scratch=root)

            lb = replay('lb')
            avg = replay('lb-avg')
            fine = replay('lb-fine')
            for mode, reference in (('lb-avg', avg), ('lb-fine', fine)):
                self.assertNotIn('lb_decisions', reference)
                measured = replay(mode, decisions=True, stats=False)
                for field in ('latency_sum_ns', 'lb', 'lb_planes'):
                    self.assertEqual(reference[field], measured[field])
                counts = measured['lb_decisions']
                self.assertEqual(counts['Single_Candidate'], 0)
                self.assertEqual(counts['Drop_Erase_Changed'], 0)
                self.assertGreater(counts['Min_Load_Tied_Dies'], 0)
                if mode == 'lb-fine':
                    for key in ('Target_Plane_Only', 'Target_Tied_Die', 'Drop_Target_WL_Changed',
                                'Drop_Program_Changed', 'Average_Changed', 'WL_Strict_Override'):
                        self.assertGreater(counts[key], 0, key)
                else:
                    self.assertEqual(counts['WL_Strict_Override'], 0)
                    self.assertEqual(counts['Drop_Target_WL_Changed'], 0)
                    self.assertEqual(counts['Drop_Load_Changed'], 0)
            space = replay('lb-fine-space')
            self.assertEqual(space['lb']['GC_Trigger_Blocks'], 71)
            self.assertEqual(space['lb']['Space_Safe_Blocks'], 100)
            self.assertEqual(space['lb']['Space_Lambda'], 1)
            self.assertEqual(space['lb']['Space_Mean_Program_ns'], avg['average_program_latency_ns'])
            self.assertEqual(space['lb']['Under_Threshold_Candidates'], 0)
            self.assertEqual(space['lb']['Space_Changed_Selections'], 0)
            self.assertEqual(space['lb_planes'], fine['lb_planes'])
            self.assertEqual(space['latency_sum_ns'], fine['latency_sum_ns'])
            self.assertEqual(space['program_latency_source'], 'CONFIGURED')
            # Both planes on each of eight dies are writable throughout this burst.
            for result in (lb, avg, fine, space):
                with self.subTest(mode=result['mode']):
                    self.assertEqual(result['lb']['Write_Pages'], 1024)
                    self.assertEqual(result['lb']['Plane_Candidates_Evaluated'], 1024 * 16)
            self.assertEqual(lb['lb']['Die_Redirections'], 0)
            self.assertEqual(avg['lb']['Die_Redirections'], 0)
            self.assertEqual(avg['latency_sum_ns'], lb['latency_sum_ns'])
            self.assertGreater(fine['lb']['Longer_Queue_Selections'], 0)
            self.assertEqual(fine['initial_block_pe'], lb['initial_block_pe'])
            without_stats = replay('lb-fine', stats=False)
            self.assertEqual(without_stats['lb'], fine['lb'])
            self.assertEqual(without_stats['latency_sum_ns'], fine['latency_sum_ns'])

            # Exercise the pressure branch while the planes are writable and above the GC trigger.
            original = replay('lb-fine', pressure=True)
            zero = replay('lb-fine-space', pressure=True, weight=0)
            stressed = replay('lb-fine-space', pressure=True)
            self.assertEqual(zero['latency_sum_ns'], original['latency_sum_ns'])
            self.assertEqual(zero['lb_planes'], original['lb_planes'])
            self.assertEqual(zero['lb']['Space_Changed_Selections'], 0)
            self.assertEqual(stressed['lb']['Under_Threshold_Candidates'], stressed['lb']['Plane_Candidates_Evaluated'])
            self.assertGreater(stressed['lb']['Space_Changed_Selections'], 0)
            self.assertNotEqual(stressed['lb_planes'], original['lb_planes'])
            self.assertEqual(stressed['lb_planes'], replay('lb-fine-space', pressure=True, stats=False)['lb_planes'])
            self.assertEqual(len(stressed['lb_planes']), 16)
            self.assertEqual(stressed['gc_executions'], 0)
            self.assertIsNone(stressed['gc_moved_pages_per_gc'])
            self.assertGreater(stressed['plane_write_jfi'], 0)
            self.assertLessEqual(stressed['plane_write_jfi'], 1)

            # Isolated requests still carry batch work, but have no dispatched work to charge.
            idle = replay('lb-fine-space', gap_ns=100_000_000)
            idle_r = replay('lb-fine-space-r', gap_ns=100_000_000)
            for field in ('In_Flight_Candidates', 'Remaining_Changed_Selections'):
                self.assertNotIn(field, idle['lb'])
                self.assertEqual(idle_r['lb'][field], 0)
            for field in ('lb_planes', 'latency_sum_ns'):
                self.assertEqual(idle_r[field], idle[field])

            # With overlapping requests, R affects rankings independently of the space term.
            busy = replay('lb-fine-space-r', pressure=True)
            self.assertEqual(busy['lb']['Plane_Candidates_Evaluated'], 16 * busy['lb']['Write_Pages'])
            self.assertGreater(busy['lb']['In_Flight_Candidates'], 0)
            self.assertGreater(busy['lb']['Remaining_Changed_Selections'], 0)
            self.assertGreater(busy['lb']['Space_Changed_Selections'], 0)
            self.assertNotEqual(busy['lb_planes'], stressed['lb_planes'])
            no_stats = replay('lb-fine-space-r', pressure=True, stats=False)
            for field in ('lb', 'lb_planes', 'latency_sum_ns'):
                self.assertEqual(busy[field], no_stats[field])
            no_penalty = replay('lb-fine-space-r', pressure=True, weight=0)
            self.assertEqual(no_penalty['lb']['Space_Changed_Selections'], 0)
            self.assertGreater(no_penalty['lb']['Remaining_Changed_Selections'], 0)

            # A longer queue of reads can cost less than a shorter queue of writes.
            mixed = replay('lb-avg', read_sectors=32)
            self.assertGreater(mixed['lb']['Longer_Queue_Selections'], 0)
            self.assertEqual(mixed['lb']['Write_Pages'], 1024)
            self.assertEqual(mixed['initial_block_pe'], lb['initial_block_pe'])
            pacs = replay('pacs-avg', read_sectors=32)
            for key in ('average_read_latency_ns', 'average_program_latency_ns'):
                self.assertEqual(mixed[key], pacs[key])
            without_stats = replay('lb-avg', stats=False, read_sectors=32)
            self.assertEqual(without_stats['lb'], mixed['lb'])
            self.assertEqual(without_stats['latency_sum_ns'], mixed['latency_sum_ns'])


if __name__ == '__main__':
    unittest.main()
