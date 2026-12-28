"""Exercise the verifier with injected errors in a real gem5 trace."""
import json
import tempfile
import unittest
from pathlib import Path

from model import HERE, build, run
from compare import capture_events
from verify import verify
from regress import compare


class CheckerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.folder = run.GEM5/'build/network_regress/cnn'
        trace = cls.folder/'timing-baseline/bus.csv'
        if not trace.exists():
            raise RuntimeError('Run regress.py --case cnn before testing the checker')
        text = json.loads((HERE/'reference/cnn.json').read_text())['text_hex']
        with tempfile.TemporaryDirectory() as tmp:
            cls.addr, cls.expected = build(Path(tmp), run.RTL, 17, 3, 1, 'random', text)
            cls.inputs = (Path(tmp)/'dmem.bin').read_bytes()
        cls.events, _ = capture_events(cls.folder, trace=trace)

    def test_missing_or_modified_rtl_event(self):
        record = json.loads((HERE/'reference/shapes.json').read_text())['gemm_20261219']['record']
        for mode in ('delete', 'change'):
            copy = dict(record, events=record['events'].copy())
            if mode == 'delete':
                del copy['events']['writes']
            else:
                copy['events']['writes'] = '0'*64
            with self.subTest(mode=mode), self.assertRaises(ValueError):
                compare(copy, record)

    def test_corruptions(self):
        def check():
            verify(self.events, self.addr, self.expected, 3, self.inputs)
        check()
        writes = self.events['writes']
        source = next(b for b in self.events['reads'] if b[1] == self.addr['dw'])
        relu = next(b for b in self.events['dbus'] if b[1] == self.addr['relu'])
        for row, index, value, error in [
                (writes[0], 3, 'ff'*32, 'conv output mismatch'),
                (writes[1], 1, writes[0][1], 'invalid write'),
                (source, 2, 'ff'*32, 'pw input mismatch'),
                (relu, 3, relu[3]^1, 'relu byte'),
                (self.events['dbus'][-1], 3, 4, 'success status')]:
            with self.subTest(error=error):
                saved = row[index]
                try:
                    row[index] = value
                    with self.assertRaisesRegex(ValueError, error):
                        check()
                finally:
                    row[index] = saved


if __name__ == '__main__':
    unittest.main()
