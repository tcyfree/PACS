"""Exercise all three LB modes with synthetic WL178 workloads after building MQSim."""
import hashlib
from pathlib import Path
import tempfile
import unittest
import xml.etree.ElementTree as ET

from wl178_replay_case import run_case
from wl178_replay_inputs import snapshot_configs


class LoadBalancingTest(unittest.TestCase):
    def test_media_time_can_outweigh_queue_length(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            condition = 'PT0_RT0'
            snapshot_configs(root, [condition], fixed_temperature=True, modes=['lb', 'lb-avg', 'lb-fine', 'pacs-avg'])
            config = root / 'config'

            def replay(mode, stats=True, read_sectors=256):
                # Eight-page writes span all dies. One-page reads concentrate work on one die.
                trace = root / f'burst{read_sectors}.csv'
                trace.write_text(''.join(
                    f'{i + 1} 0 {i * 256} {read_sectors if i % 3 == 0 else 256} {int(i % 3 == 0)}\n'
                    for i in range(192)))
                meta = dict(sha256=hashlib.sha256(trace.read_bytes()).hexdigest(),
                            reads=64, writes=128, write_pages=1024)
                xml = config / condition / (mode + '.xml')
                if not stats:
                    tree = ET.parse(xml)
                    tree.find('.//Workload_Intensity_Stats_Enabled').text = 'false'
                    xml = xml.with_name(mode + '-no-stats.xml')
                    tree.write(xml)
                return run_case(trace=trace, name=trace.stem, mode=mode, condition=condition, factor='1',
                                config=xml, workload=config / 'workload.xml', simulator=config / 'MQSim',
                                trace_tool=config / 'trace_tools', meta=meta, output=root / trace.stem / xml.stem,
                                scratch=root)

            lb = replay('lb')
            avg = replay('lb-avg')
            fine = replay('lb-fine')
            # Both planes on each of eight dies are writable throughout this burst.
            for result in (lb, avg, fine):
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
