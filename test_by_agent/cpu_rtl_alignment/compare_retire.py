#!/usr/bin/env python3
"""Compare Mikui VCS and gem5 retire-to-retire timing by architectural PC."""

import argparse
import csv
import re
from pathlib import Path


RTL_LINE = re.compile(r"^([0-9a-fA-F]+):\s+([0-9]+)")
GEM5_PC = re.compile(r"\bretire_pc=(0x[0-9a-fA-F]+)")
GEM5_CYCLE = re.compile(r"\bcpu_cycle=([0-9]+)")


def read_rtl(path, time_per_cycle):
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    if lines and lines[0].startswith("Time("):
        divisor = time_per_cycle or 10
        events = []
        for row in csv.reader(lines[1:]):
            if len(row) >= 4 and row[1] == "1":
                events.append((int(row[2], 16), int(row[0]) // divisor))
        return events

    divisor = time_per_cycle or 10000
    events = []
    for line in lines:
        match = RTL_LINE.search(line)
        if match:
            events.append((int(match.group(1), 16), int(match.group(2)) // divisor))
    return events


def read_gem5(path):
    events = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if "retire=1" not in line:
            continue
        pc_match = GEM5_PC.search(line)
        cycle_match = GEM5_CYCLE.search(line)
        if pc_match and cycle_match:
            events.append((int(pc_match.group(1), 16), int(cycle_match.group(1))))
    return events


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--rtl-trace", type=Path, required=True)
    parser.add_argument("--gem5-trace", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--rtl-time-per-cycle", type=int, default=0,
                        help="override timestamp units per 10 ns CPU cycle")
    args = parser.parse_args()

    rtl = read_rtl(args.rtl_trace, args.rtl_time_per_cycle)
    gem5 = read_gem5(args.gem5_trace)
    rtl_by_pc = {pc: cycle for pc, cycle in rtl}
    gem5_by_pc = {pc: cycle for pc, cycle in gem5}
    common = [pc for pc, _ in rtl if pc in gem5_by_pc]
    if len(common) < 2:
        raise SystemExit("not enough common retire events")

    args.out.parent.mkdir(parents=True, exist_ok=True)
    mismatches = 0
    with args.out.open("w", newline="", encoding="ascii") as output:
        writer = csv.writer(output)
        writer.writerow(("pc", "rtl_cycle", "gem5_cycle", "rtl_delta",
                         "gem5_delta", "match"))
        previous = None
        for pc in common:
            rtl_cycle = rtl_by_pc[pc]
            gem5_cycle = gem5_by_pc[pc]
            if previous is None:
                rtl_delta = gem5_delta = ""
                match = "ANCHOR"
            else:
                rtl_delta = rtl_cycle - rtl_by_pc[previous]
                gem5_delta = gem5_cycle - gem5_by_pc[previous]
                match = "PASS" if rtl_delta == gem5_delta else "FAIL"
                mismatches += int(match == "FAIL")
            writer.writerow(("0x{:08x}".format(pc), rtl_cycle, gem5_cycle,
                             rtl_delta, gem5_delta, match))
            previous = pc
    print("common_retire_events={} mismatches={} status={}".format(
        len(common), mismatches, "PASS" if mismatches == 0 else "FAIL"))
    raise SystemExit(1 if mismatches else 0)


if __name__ == "__main__":
    main()
