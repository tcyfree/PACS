"""Exercise both LB modes with a synthetic WL178 workload after building MQSim."""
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
            snapshot_configs(root, [condition], fixed_temperature=True, modes=['lb', 'lb-fine'])
            config = root / 'config'
            # Eight pages per request span the eight dies. Bursts mix reads and writes.
            trace = root / 'burst.csv'
            trace.write_text(''.join(f'{i + 1} 0 {i * 256} 256 {int(i % 3 == 0)}\n' for i in range(192)))
            meta = dict(sha256=hashlib.sha256(trace.read_bytes()).hexdigest(),
                        reads=64, writes=128, write_pages=1024)

            def replay(mode, stats=True):
                xml = config / condition / (mode + '.xml')
                if not stats:
                    tree = ET.parse(xml)
                    tree.find('.//Workload_Intensity_Stats_Enabled').text = 'false'
                    xml = xml.with_name('lb-fine-no-stats.xml')
                    tree.write(xml)
                return run_case(trace=trace, name=trace.stem, mode=mode, condition=condition, factor='1',
                                config=xml, workload=config / 'workload.xml', simulator=config / 'MQSim',
                                trace_tool=config / 'trace_tools', meta=meta, output=root / xml.stem, scratch=root)

            lb = replay('lb')
            fine = replay('lb-fine')
            self.assertEqual(lb['lb'], {'Write_Pages': 1024, 'Die_Redirections': 0})
            self.assertEqual(fine['lb']['Write_Pages'], meta['write_pages'])
            self.assertGreater(fine['lb']['Longer_Queue_Selections'], 0)
            self.assertEqual(fine['initial_block_pe'], lb['initial_block_pe'])
            without_stats = replay('lb-fine', stats=False)
            self.assertEqual(without_stats['lb'], fine['lb'])
            self.assertEqual(without_stats['latency_sum_ns'], fine['latency_sum_ns'])


if __name__ == '__main__':
    unittest.main()
