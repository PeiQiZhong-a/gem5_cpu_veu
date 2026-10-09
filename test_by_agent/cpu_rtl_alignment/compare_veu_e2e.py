#!/usr/bin/env python3
"""Compare the CPU-to-VEU-to-SRAM edge timing of RTL and gem5."""

import argparse
import csv
import re
from pathlib import Path


KV = re.compile(r"([A-Za-z0-9_]+)=([^\s]+)")


def rows(path):
    with path.open(newline="", encoding="utf-8") as source:
        return list(csv.DictReader(source))


def bit_value(text):
    value = text.strip().lower()
    if "x" in value or "z" in value:
        return None
    return int(value, 2)


def first_time(records, predicate):
    for record in records:
        if predicate(record):
            return int(record["Time(1ns)"])
    raise RuntimeError("required RTL event was not found")


def parse_cycle_trace(path):
    parsed = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        fields = dict(KV.findall(line))
        if "edge" in fields:
            fields["_edge"] = int(fields["edge"], 0)
            parsed.append(fields)
    return parsed


def nonzero(fields, name):
    return int(fields.get(name, "0"), 0) != 0


def first_edge(records, predicate):
    for record in records:
        if predicate(record):
            return record["_edge"]
    raise RuntimeError("required gem5 event was not found")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rtl-events", type=Path, required=True)
    parser.add_argument("--rtl-boundaries", type=Path, required=True)
    parser.add_argument("--rtl-destination", type=Path, required=True)
    parser.add_argument("--gem5-cycle-trace", type=Path, required=True)
    parser.add_argument("--gem5-veu-trace", type=Path, required=True)
    parser.add_argument("--write-address", type=lambda value: int(value, 0),
                        required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()

    rtl_events = rows(args.rtl_events)
    event_names = list(rtl_events[0])
    vestart = next(name for name in event_names if name.endswith("/csr_vestart"))
    ready = next(name for name in event_names if name.endswith("/csr_ready_veu"))
    rtl_cpu_issue_ns = first_time(
        rtl_events, lambda row: bool(bit_value(row[vestart])))
    rtl_creq_ns = first_time(
        rtl_events,
        lambda row: bool(bit_value(row[vestart])) and bit_value(row[ready]) == 1)

    rtl_boundaries = rows(args.rtl_boundaries)
    boundary_names = list(rtl_boundaries[0])
    lock_start = next(name for name in boundary_names
                      if name.endswith("/veu_crossbar_start"))
    lock_finish = next(name for name in boundary_names
                       if name.endswith("/veu_crossbar_done"))
    veu_enable = next(name for name in boundary_names
                      if name.endswith("/veu_sram_enable"))
    veu_wstrb = next(name for name in boundary_names
                     if name.endswith("/veu_sram_wstrb"))
    rtl_lock_start_ns = first_time(
        rtl_boundaries, lambda row: bit_value(row[lock_start]) == 1)
    rtl_lock_finish_ns = first_time(
        rtl_boundaries, lambda row: bit_value(row[lock_finish]) == 1)
    rtl_write_request_ns = first_time(
        rtl_boundaries,
        lambda row: bit_value(row[veu_enable]) == 1 and
        bool(bit_value(row[veu_wstrb])))

    destination = rows(args.rtl_destination)
    memory_columns = [name for name in destination[0] if name != "Time(1ns)"]
    initial = [bit_value(destination[0][name]) for name in memory_columns]
    if any(value is None for value in initial):
        raise RuntimeError("RTL destination memory has unknown initial data")
    rtl_commit_ns = first_time(
        destination,
        lambda row: [bit_value(row[name]) for name in memory_columns] != initial)
    final_words = [bit_value(destination[-1][name]) for name in memory_columns]

    gem5_cycles = parse_cycle_trace(args.gem5_cycle_trace)
    gem5_creq = first_edge(
        gem5_cycles,
        lambda row: row.get("hc_req") == "1" and nonzero(row, "hc_ve_start"))
    # The CPU trace is an evaluate-before-clock snapshot.  The CBU request
    # became visible immediately after the preceding edge and is sampled by
    # TimingVEU on gem5_creq, exactly like RTL vestart at 475/485 ns.
    gem5_cpu_issue = gem5_creq - 1
    gem5_commit = first_edge(
        gem5_cycles,
        lambda row: row.get("veu_req") == "1" and
        row.get("veu_write") == "1" and
        int(row.get("veu_addr", "0"), 0) == args.write_address)

    veu_trace = rows(args.gem5_veu_trace)
    veu_events = {name: [int(row["cycle"]) for row in veu_trace
                         if row["event"] == name]
                  for name in ("operation_start", "lock_start", "write_request",
                               "lock_finish", "operation_finish")}
    for name, cycles in veu_events.items():
        if len(cycles) != 1:
            raise RuntimeError(
                "gem5 VEU event {} count is {}, expected one".format(
                    name, len(cycles)))

    rtl_metrics = {
        "cpu_issue_to_sram_commit": (rtl_commit_ns - rtl_cpu_issue_ns) // 10,
        "creq_to_sram_commit": (rtl_commit_ns - rtl_creq_ns) // 10,
        "creq_to_write_request": (rtl_write_request_ns - rtl_creq_ns) // 10,
        "creq_to_lock_start": (rtl_lock_start_ns - rtl_creq_ns) // 10,
        "creq_to_lock_finish": (rtl_lock_finish_ns - rtl_creq_ns) // 10,
    }
    gem5_metrics = {
        "cpu_issue_to_sram_commit": gem5_commit - gem5_cpu_issue,
        "creq_to_sram_commit": gem5_commit - gem5_creq,
        "creq_to_write_request":
            veu_events["write_request"][0] - veu_events["operation_start"][0],
        "creq_to_lock_start":
            veu_events["lock_start"][0] - veu_events["operation_start"][0],
        "creq_to_lock_finish":
            veu_events["lock_finish"][0] - veu_events["operation_start"][0],
    }

    args.out.parent.mkdir(parents=True, exist_ok=True)
    failures = 0
    with args.out.open("w", newline="", encoding="ascii") as output:
        writer = csv.writer(output)
        writer.writerow(("metric", "rtl_cycles", "gem5_cycles", "match"))
        for metric in rtl_metrics:
            match = rtl_metrics[metric] == gem5_metrics[metric]
            failures += int(not match)
            writer.writerow((metric, rtl_metrics[metric], gem5_metrics[metric],
                             "PASS" if match else "FAIL"))

    expected_word = 0xfefefefe
    functional = all(word == expected_word for word in final_words)
    failures += int(not functional)
    print("timing_mismatches={} rtl_final_words={} functional={} status={}".format(
        failures - int(not functional),
        ":".join("{:08x}".format(word or 0) for word in final_words),
        "PASS" if functional else "FAIL",
        "PASS" if failures == 0 else "FAIL"))
    raise SystemExit(1 if failures else 0)


if __name__ == "__main__":
    main()
