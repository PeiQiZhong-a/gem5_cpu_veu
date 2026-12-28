"""Exercise trace and reference failures using the legacy regression output."""
import csv
import gzip
import json
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import run
from compare import ENTRY, capture_events, check_boot, differences


class IntegrityTest(unittest.TestCase):
    def test_stale_trace(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            out = folder / "timing"
            out.mkdir()
            bus = out / "bus.csv"
            bus.write_text("previous result")
            args = SimpleNamespace(gem5="gem5")
            for mode in ("missing", "empty", "nonzero"):
                def simulator(cmd, **kwargs):
                    trace = Path(cmd[cmd.index("--sau-trace") + 1])
                    if mode != "missing":
                        trace.write_text("" if mode == "empty" else "partial")
                    return SimpleNamespace(returncode=int(mode == "nonzero"))

                with self.subTest(mode=mode), patch("run.subprocess.run", simulator):
                    with self.assertRaises(ValueError):
                        run.execute(args, folder, "timing")
                    self.assertEqual(bus.read_text(), "previous result")

    def test_wave_alias(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            args = SimpleNamespace(out=root/"out", waves=root/"waves")
            args.out.mkdir()
            (args.waves/"ordinary").mkdir(parents=True)
            (args.out/"ordinary").symlink_to(args.waves/"ordinary")
            with self.assertRaisesRegex(ValueError, "separate"):
                run.case_output(args, "ordinary")

    def test_missing_reference_fields(self):
        with gzip.open(run.HERE/"reference/ordinary.json.gz", "rt") as stream:
            ref = json.load(stream)
        for group, field in (("boot", "responses"), ("events", "csr")):
            bad = dict(ref)
            bad[group] = ref[group].copy()
            del bad[group][field]
            with self.subTest(group=group), self.assertRaisesRegex(ValueError, "Incomplete"):
                if group == "boot":
                    check_boot(bad, ref)
                else:
                    list(differences(bad, ref))

    def test_corrupt_bus(self):
        folder = run.GEM5/"build/yinglong_sau/ordinary"
        trace = folder/"timing-baseline/bus.csv"
        with trace.open() as stream:
            reader = csv.DictReader(stream)
            rows = list(reader)
        begin = next(i for i, r in enumerate(rows)
                     if r["ibus_req"] == "1" and int(r["ibus_addr"]) == ENTRY)
        load = next(i for i, r in enumerate(rows[begin:], begin)
                    if r["dbus_req"] == "1" and r["dbus_wstrb"] == "0")
        reply = next(r for r in rows[load+1:] if r["dbus_in_resp"] == "1")
        for row, key, value, error in (
                (reply, "dbus_in_rdata", str(int(reply["dbus_in_rdata"]) ^ 1), "DBus read mismatch"),
                (reply, "dbus_in_resp", "0", "Missing DBus response"),
                (rows[-1], "dropped", "1", "SAU request dropped"),
                (rows[-1], "start", "1", "Unfinished SAU command")):
            with self.subTest(key=key), tempfile.TemporaryDirectory() as tmp:
                bad = Path(tmp)/"bus.csv"
                saved, row[key] = row[key], value
                with bad.open("w", newline="") as stream:
                    writer = csv.DictWriter(stream, fieldnames=reader.fieldnames)
                    writer.writeheader()
                    writer.writerows(rows)
                row[key] = saved
                with self.assertRaisesRegex(ValueError, error):
                    capture_events(folder, trace=bad)


if __name__ == "__main__":
    unittest.main()
