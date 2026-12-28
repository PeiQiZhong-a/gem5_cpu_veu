"""Run the ROM from reset and verify DMA and entry state against RTL."""
import csv
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from compare import PERIOD_PS, collect_boot, gem5_edges

HERE = Path(__file__).resolve().parent
GEM5 = HERE.parents[2]
CONFIG = GEM5 / "configs/brs"
sys.path.insert(0, str(CONFIG))
from yinglong_boot import validate_images


class BootTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.imem = self.folder / "imem.bin"
        self.dmem = self.folder / "dmem.bin"
        self.dmem.write_bytes(bytes(range(256)) * 256)

    def images(self, code, data):
        # After the first application fetch, signal success and stop.
        program = struct.pack("<6I", code, data, 0x4001e2b7, 0x00200313,
                              0x0062a223, 0x0000006f)
        self.imem.write_bytes(program.ljust(code, b"\0"))
        validate_images(self.imem, self.dmem)

    def run_boot(self, code, data):
        self.images(code, data)
        out = Path(tempfile.mkdtemp(dir=str(self.folder)))
        binary = os.environ.get("GEM5", str(GEM5 / "build/SAU/gem5.fast"))
        subprocess.run([binary, "--outdir=" + str(out),
                        str(CONFIG / "run_pipeline_mini.py"),
                        "--mem-system", "rtl-dut-kui-tb", "--yinglong-boot",
                        "--imem-image", str(self.imem), "--dmem-image", str(self.dmem),
                        "--sau-trace", "bus.csv", "--max-cycles", "12000"],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        edges = gem5_edges(out / "bus.csv")
        entry, boot = collect_boot(edges)
        self.assertTrue(any(e["dbus_req"] and e["dbus_addr"] == 0x4001e004
                            and e["dbus_wdata"] == 2 for e in edges))
        transferred = b"".join(bytes.fromhex(w)[::-1] for _, _, w in boot["dma"])
        self.assertEqual(transferred, self.imem.read_bytes() + self.dmem.read_bytes()[:data])
        self.assertEqual([r[1] for r in boot["reads"]], [w[2] for w in boot["dma"]])
        return entry, boot

    def test_rtl_entries(self):
        with (HERE / "boot.csv").open() as stream:
            rows = list(csv.DictReader(stream))
        self.assertEqual(len(rows), 37)
        for row in rows:
            code, data = int(row["code_bytes"]), int(row["data_bytes"])
            with self.subTest(code=code, data=data):
                entry, boot = self.run_boot(code, data)
                self.assertEqual(entry["r_mcycle"], int(row["rtl_mcycle"]))
                self.assertEqual(entry["r_write_pointer"], int(row["rtl_btb_index"]))
                # The first active CPU edge is RTL edge 78. gem5 labels it 1.
                self.assertEqual((entry["edge"] + 77) * PERIOD_PS + PERIOD_PS // 2,
                                 int(row["rtl_entry_ps"]))
                starts = [i for i, a, _, _ in boot["dbus"] if a == 0x4001a044]
                self.assertEqual(len(starts), 2)
                self.assertEqual([t - s for t, s in zip(boot["done"], starts)],
                                 [int(row["rtl_code_dma_cycles"]),
                                  int(row["rtl_data_dma_cycles"])])

    def test_invalid_lengths(self):
        for code, data in [(240, 0), (241, 640), (240, 641), (240, 65568)]:
            with self.assertRaises(ValueError):
                self.images(code, data)
        self.dmem.write_bytes(bytes(32))
        with self.assertRaises(ValueError):
            self.images(240, 640)


if __name__ == "__main__":
    unittest.main()
