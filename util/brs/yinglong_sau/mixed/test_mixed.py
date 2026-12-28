"""Check the VADD lifecycle independently of the SRAM payload tests."""
import tempfile
import unittest
from pathlib import Path

from mixed import ENTRY, gem_vector


class VaddTraceTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.trace = self.folder/'edges.log'
        self.trace.write_text(
            f'edge=0 ibus_req=1 ibus_addr={ENTRY} hc_req=0 hc_valid=0 '
            'veu_req=0 veu_rresp=0 veu_sram_accept=0 veu_sram_drop=0\n')
        self.rows = []
        for start in (442, 506, 570, 634):
            for delay, event in [(0, 'operation_start'), (1, 'lock_start'),
                                 (37, 'lock_finish'), (37, 'operation_finish')]:
                detail = 'profile_id=rtl_vadd_c8;' if event == 'operation_start' else ''
                self.rows.append(f'{start+delay},{event},0,vadd,2048,2048,{detail}\n')

    def observe(self, rows):
        (self.folder/'veu.csv').write_text(
            'cycle,event,addr,op,requested_vlen,effective_vlen,detail\n' + ''.join(rows))
        return gem_vector(self.folder, self.trace)

    def test_valid_locks(self):
        vector = self.observe(self.rows)
        self.assertEqual(vector['start'], [444, 508, 572, 636])
        self.assertEqual(vector['done'], [480, 544, 608, 672])

    def test_missing_operations(self):
        for event in ('operation_start', 'operation_finish'):
            with self.subTest(event=event):
                with self.assertRaisesRegex(ValueError, 'operation_start/finish'):
                    self.observe(row for row in self.rows if event not in row)

    def test_early_issue(self):
        rows = self.rows.copy()
        rows[0] = rows[0].replace('442,', '441,')
        with self.assertRaisesRegex(ValueError, 'operation_start/finish'):
            self.observe(rows)

    def test_wrong_profile(self):
        rows = self.rows.copy()
        rows[0] = rows[0].replace('rtl_vadd_c8', 'rtl_vadd_c16')
        with self.assertRaisesRegex(ValueError, 'VEU profile'):
            self.observe(rows)


if __name__ == '__main__':
    unittest.main()
