"""Synthetic WL178 regression tests for the page-greedy PACS space policy."""
import hashlib
from pathlib import Path
import tempfile
import unittest
import xml.etree.ElementTree as ET

from wl178_replay_case import run_case
from wl178_replay_inputs import snapshot_configs


class PacsFineSpaceTest(unittest.TestCase):
    def test_space_ranking(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            condition = 'PT0_RT0'
            snapshot_configs(root, [condition], fixed_temperature=True, modes=['pacs-fine', 'pacs-fine-space'])
            config = root / 'config'
            trace = root / 'burst.csv'
            count = 3072
            trace.write_text(''.join(f'{i+1} 0 {i*256} 256 {int(i % 3 == 0)}\n' for i in range(count)))
            meta = dict(sha256=hashlib.sha256(trace.read_bytes()).hexdigest(), reads=count // 3,
                        writes=count * 2 // 3, write_pages=count * 16 // 3)

            def replay(mode, occupancy, weight=None, cross=True):
                xml = config / condition / (mode + '.xml')
                tree = ET.parse(xml)
                tree.find('.//Preconditioning_Physical_Page_Occupancy_Percentage').text = str(occupancy)
                tree.find('.//PACS_Cross_Channel_Enabled').text = str(cross).lower()
                if weight is not None:
                    tree.find('.//PACS_Space_Lambda').text = str(weight)
                xml = xml.with_name(f'{mode}-{occupancy}-{weight}-{cross}.xml')
                tree.write(xml)
                return run_case(trace=trace, name=trace.stem, mode=mode, condition=condition, factor='1',
                                config=xml, workload=config / 'workload.xml', simulator=config / 'MQSim',
                                trace_tool=config / 'trace_tools', meta=meta, output=root / xml.stem, scratch=root)

            for occupancy, weight in [(90, None), (94, 0)]:
                with self.subTest(occupancy=occupancy, weight=weight):
                    fine = replay('pacs-fine', occupancy)
                    space = replay('pacs-fine-space', occupancy, weight)
                    self.assertEqual(space['pacs']['Space_Changed_Selections'], 0)
                    self.assertEqual(space['pacs']['Under_Threshold_Candidates'] > 0, occupancy == 94)
                    for field in ('latency_sum_ns', 'pacs_planes', 'gc_executions'):
                        self.assertEqual(space[field], fine[field])
            active = replay('pacs-fine-space', 94)
            self.assertEqual(active['program_latency_source'], 'CONFIGURED')
            self.assertEqual(active['pacs_write_allocation'], 'PAGE_GREEDY')
            self.assertEqual(active['pacs_cross_channel_gain_beta'], 0.5)
            self.assertEqual(active['pacs']['Space_Safe_Blocks'], 100)
            self.assertEqual(active['pacs']['GC_Trigger_Blocks'], 71)
            self.assertEqual(active['pacs']['Space_Lambda'], 1)
            self.assertEqual(active['pacs']['Under_Threshold_Candidates'], 16 * meta['write_pages'])
            self.assertGreater(active['pacs']['Space_Changed_Selections'], 0)
            self.assertNotEqual(active['pacs_planes'], fine['pacs_planes'])
            local = replay('pacs-fine-space', 94, cross=False)
            self.assertEqual(local['pacs']['Plane_Candidates_Evaluated'], 4 * meta['write_pages'])
            self.assertFalse(local['pacs_cross_channel_enabled'])


if __name__ == '__main__':
    unittest.main()
