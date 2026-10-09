#!/usr/bin/env python3
"""Validate the one-vector VADD gem5 run used for RTL cycle alignment."""

import argparse
import csv
import json
import re
from pathlib import Path


STAT_PREFIX = "system.pipeline."


def read_stats(path):
    stats = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[0].startswith(STAT_PREFIX):
            try:
                stats[fields[0][len(STAT_PREFIX):]] = int(float(fields[1]))
            except ValueError:
                pass
    return stats


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--metadata", type=Path, required=True)
    parser.add_argument("--stats", type=Path, required=True)
    parser.add_argument("--trace", type=Path, required=True)
    parser.add_argument("--run-log", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()

    metadata = json.loads(args.metadata.read_text(encoding="utf-8"))
    stats = read_stats(args.stats)
    expected_stats = {
        "veu_operation_start_count": 1,
        "veu_operation_complete_count": 1,
        "veu_chunks": 1,
        "veu_memory_reads": 2,
        "veu_memory_writes": 1,
        "veu_profile_hits": 1,
        "veu_profile_misses": 0,
        "veu_profile_fallbacks": 0,
        "veu_timing_rtl_sim_uses": 1,
        "veu_timing_legacy_uses": 0,
        "veu_timing_default_uses": 0,
        "veu_control_timing_rtl_sim_uses": 1,
        "veu_control_timing_default_uses": 0,
        "veu_unexpected_responses": 0,
        "veu_illegal_operations": 0,
        "veu_current_outstanding_reads": 0,
    }
    errors = []
    for name, expected in expected_stats.items():
        actual = stats.get(name)
        if actual != expected:
            errors.append("{}={} expected {}".format(name, actual, expected))

    with args.trace.open(newline="", encoding="utf-8") as source:
        events = list(csv.DictReader(source))
    by_event = {}
    for row in events:
        by_event.setdefault(row["event"], []).append(row)
    for name, expected in {
            "operation_start": 1, "operation_finish": 1,
            "read_request": 2, "read_response": 2,
            "write_request": 1, "write_response": 1}.items():
        if len(by_event.get(name, [])) != expected:
            errors.append("{} count={} expected {}".format(
                name, len(by_event.get(name, [])), expected))

    read_addresses = sorted(
        int(row["addr"], 0) for row in by_event.get("read_request", []))
    write_addresses = [
        int(row["addr"], 0) for row in by_event.get("write_request", [])]
    if read_addresses != sorted(metadata["read_addresses"]):
        errors.append("read addresses do not match metadata")
    if write_addresses != metadata["write_addresses"]:
        errors.append("write addresses do not match metadata")
    writes = by_event.get("write_request", [])
    if writes:
        if int(writes[0]["wstrb"], 0) != 0xffff:
            errors.append("destination write strobe is not 0xffff")
        if writes[0]["data"].lower() != "fe" * 16:
            errors.append("destination write data is not sixteen 0xfe bytes")

    x10_pattern = re.compile(r"\brd=x10\s+data=(0x[0-9a-fA-F]+)")
    x10_values = [int(match.group(1), 0)
                  for line in args.run_log.read_text(
                      encoding="utf-8", errors="replace").splitlines()
                  if (match := x10_pattern.search(line))]
    if not x10_values or x10_values[-1] != 0:
        errors.append("final retired x10 is not zero")

    result = {
        "status": "FAIL" if errors else "PASS",
        "case": metadata["case"],
        "vlen": metadata["vlen"],
        "functional_x10": x10_values[-1] if x10_values else None,
        "profile_hits": stats.get("veu_profile_hits"),
        "profile_fallbacks": stats.get("veu_profile_fallbacks"),
        "errors": errors,
    }
    args.out.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print("status={} profile_hits={} fallbacks={} errors={}".format(
        result["status"], result["profile_hits"],
        result["profile_fallbacks"], len(errors)))
    raise SystemExit(1 if errors else 0)


if __name__ == "__main__":
    main()
