#!/usr/bin/env python3
"""Yinglong SAU firmware generation, RTL capture and gem5 replay."""
import argparse
import csv
import gzip
import json
import subprocess
import sys
import tempfile
from pathlib import Path

from cases import CASES, DIAGNOSTICS, EXTENDED, HERE, MODE_PROBES, build, digest
from compare import PERIOD_PS, check, check_boot, collect, differences

GEM5 = HERE.parents[2]
RTL = GEM5.parents[1]/"npu_lpnpu-yinglong-develop-test"


def case_output(args, name):
    """Protect a captured image before any build can overwrite it."""
    folder = args.out/name
    if args.waves:
        check((args.waves/name).resolve() != folder.resolve(),
              "Keep the wave source and output separate")
    return folder


def capture(args, name, folder):
    diagnostic = name in DIAGNOSTICS
    if args.waves:
        src = args.waves/name
        check(digest(src) == digest(folder), f"{name} captured firmware differs")
    else:
        src = folder
        subprocess.run(["bash", str(HERE/"rtl.sh"), str(folder), str(args.rtl_build),
                        str(args.rtl/"tools/npi_fsdb_probe/npi_fsdb_probe")], check=True)
    ref = collect(src, rtl=True, diagnostic=diagnostic)
    check("dma" in ref["boot"], "Incomplete boot trace, recapture with rtl.sh")
    expected = "TEST FAILED" if ref["errors"] else "TEST PASSED"
    check(expected in (src/"rtl.log").read_text(), "Testbench and CPU status disagree")
    ref["text_hex"] = (folder/"text.bin").read_bytes().hex()
    target = args.out/"reference"/(name+".json.gz")
    target.parent.mkdir(parents=True, exist_ok=True)
    with gzip.GzipFile(str(target), "wb", mtime=0) as stream:
        stream.write(json.dumps(ref, separators=(",", ":")).encode())
    return ref


def execute(args, folder, backend, cold=False, cycles=500000):
    title = "cold" if cold else backend
    out = folder/title
    out.mkdir(exist_ok=True)
    cmd = [str(args.gem5), "--outdir="+str(out),
           str(GEM5/"configs/brs/run_pipeline_mini.py"),
           "--mem-system", "rtl-dut-kui-tb", "--sau-model", backend, "--no-icache",
           "--imem-image", "imem.bin", "--dmem-image", "dmem.bin",
           "--max-cycles", str(cycles)]
    if not cold:
        cmd.append("--yinglong-boot")
    # A successful process exit alone does not establish that it wrote a trace.
    # Keep the last good trace until a new nonempty file is available.
    with tempfile.TemporaryDirectory(dir=str(out.resolve())) as tmp:
        trace = Path(tmp)/"bus.csv"
        cmd.extend(["--sau-trace", str(trace)])
        with (out/"gem5.log").open("w") as log:
            result = subprocess.run(cmd, cwd=folder, stdout=subprocess.DEVNULL, stderr=log)
        check(result.returncode == 0, f"gem5 failed, see {out/'gem5.log'}")
        check(trace.is_file() and trace.stat().st_size > 0,
              f"Missing or empty gem5 trace, see {out/'gem5.log'}")
        trace.replace(out/"bus.csv")
    return title


def simulate(args, folder, backend, cold=False, diagnostic=False):
    title = execute(args, folder, backend, cold)
    return collect(folder, trace=title+"/bus.csv", diagnostic=diagnostic)


def run_case(args, name):
    folder = case_output(args, name)
    diagnostic = name in DIAGNOSTICS
    if args.rtl_build or args.waves:
        build(name, folder, args.rtl)
        ref = capture(args, name, folder)
    else:
        with gzip.open(HERE/"reference"/(name+".json.gz"), "rt") as stream:
            ref = json.load(stream)
        build(name, folder, args.rtl, None if args.recompile else ref["text_hex"])
    check(digest(folder) == ref["sha256"], "Firmware SHA256 differs, capture the new RTL trace")
    check(ref["errors"] == 0 or diagnostic, "Unexpected RTL arithmetic failure")

    # The CPU executes the ROM and configures DMA itself. No measured
    # entry state or reference trace is passed into the simulator.
    baseline = simulate(args, folder, "timing-baseline", diagnostic=diagnostic)
    check_boot(ref, baseline)
    diff = list(differences(ref, baseline))
    check(not diff, "timing-baseline " + " | ".join(diff))
    candidate = simulate(args, folder, "timing")
    check_boot(ref, candidate)
    if ref["errors"]:
        # A mathematically corrected writeback changes the firmware error
        # loop. Keep both traces and report that change separately.
        check(candidate["mcycle"] == ref["mcycle"], "Candidate driver count differs")
        for key in ("start", "done", "busy", "reads", "result", "csr"):
            check(candidate["events"][key] == ref["events"][key],
                  "Candidate timing differs on " + key)
        def positions(data):
            return [x[:3] for x in data["events"]["writes"]]

        check(positions(candidate) == positions(ref), "Candidate write timing differs")
    else:
        diff = list(differences(ref, candidate))
        check(not diff, "timing " + " | ".join(diff))
    cold = simulate(args, folder, "timing", cold=True)
    events = ref["events"]
    spans = list(zip(events["start"], events["done"]))
    cold_events = cold["events"]
    cold_spans = list(zip(cold_events["start"], cold_events["done"]))
    check([b-a for a, b in spans] == [b-a for a, b in cold_spans],
          "Cold-start command durations differ")
    cold_diff = [line.split()[0] for line in differences(ref, cold)]
    with (folder/"commands.csv").open("w", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(["case", "index", "rtl_start", "rtl_done", "gem5_start", "gem5_done",
                         "duration", "rtl_start_ps", "rtl_done_ps", "cold_start", "cold_done"])
        for idx, (start, done) in enumerate(spans):
            writer.writerow([name, idx+1, start, done, candidate["events"]["start"][idx],
                             candidate["events"]["done"][idx], done-start,
                             ref["entry_ps"] + start*PERIOD_PS,
                             ref["entry_ps"] + done*PERIOD_PS, *cold_spans[idx]])
    status = "RTL_GOLDEN_DIFF" if ref["errors"] else "PASS"
    if name in MODE_PROBES:
        status = "RTL_GEMM_PATH"
    return dict(case=name, status=status,
                bytes=ref["output_bytes"], commands=len(spans),
                rtl_mcycle=ref["mcycle"], baseline_mcycle=baseline["mcycle"],
                timing_mcycle=candidate["mcycle"], cold_mcycle=cold["mcycle"],
                rtl_to_status=ref["to_status"], timing_to_status=candidate["to_status"],
                reads=len(events["reads"]), writes=len(events["writes"]),
                rtl_errors=ref["errors"], baseline_errors=baseline["errors"],
                timing_errors=candidate["errors"], boot_btb_index=ref["boot_btb_index"],
                boot_mcycle=ref["boot_mcycle"], gem5_boot_btb_index=candidate["boot_btb_index"],
                gem5_boot_mcycle=candidate["boot_mcycle"], cold_diff="/".join(cold_diff),
                entry_ps=ref["entry_ps"], rtl_boot_cycles=ref["boot"]["entry"],
                gem5_boot_cycles=baseline["boot"]["entry"],
                dma_beats=len(ref["boot"].get("dma", [])),
                dma_done="/".join(map(str, ref["boot"].get("done", []))),
                durations="/".join(str(e-s) for s, e in spans), sha256=ref["sha256"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--gem5", type=Path, default=GEM5/"build/SAU/gem5.fast")
    parser.add_argument("--out", type=Path, default=GEM5/"build/yinglong_sau")
    parser.add_argument("--rtl", type=Path, default=RTL, help="Yinglong repository")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--rtl-build", type=Path, help="Live VCS build directory, 64 KiB per bank")
    mode.add_argument("--waves", type=Path, help="Recheck previously captured case directories")
    mode.add_argument("--recompile", action="store_true", help="Rebuild CPU firmware before replay")
    extra = list(DIAGNOSTICS) + list(MODE_PROBES)
    parser.add_argument("--case", nargs="+", choices=CASES+extra+EXTENDED)
    parser.add_argument("--diagnostics", action="store_true",
                        help="Include arithmetic discrepancies and PE mode probes")
    parser.add_argument("--strict", action="store_true",
                        help="Return nonzero if any selected case has a status other than PASS")
    args = parser.parse_args()
    for key in ("gem5", "rtl", "out", "rtl_build", "waves"):
        if getattr(args, key):
            setattr(args, key, getattr(args, key).resolve())
    if not args.gem5.is_file():
        parser.error(f"Missing {args.gem5}, see README.md")
    if args.waves == args.out:
        parser.error("Use a separate output directory for wave replay")
    if args.rtl_build:
        options = args.rtl_build/".compile_options"
        if options.is_file() and options.read_text().splitlines()[0].strip() != "64":
            parser.error("Rebuild the RTL with SAU_SRAM_KB=64 before this suite")
    args.out.mkdir(parents=True, exist_ok=True)
    names = args.case or CASES + (extra if args.diagnostics else [])
    results, failed = [], []
    for name in names:
        try:
            row = run_case(args, name)
            results.append(row)
            print(f"{name:14} {row['status']:13} mcycle={row['rtl_mcycle']} "
                  f"commands={row['commands']} errors(RTL/timing)="
                  f"{row['rtl_errors']}/{row['timing_errors']}", flush=True)
        except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as exc:
            print(f"{name} FAIL {exc}", file=sys.stderr, flush=True)
            failed.append(dict(case=name, status="FAIL", reason=str(exc)))
    with (args.out/"summary.csv").open("w", newline="") as stream:
        columns = list(results[0]) if results else ["case", "status"]
        if failed:
            columns.append("reason")
        writer = csv.DictWriter(stream, fieldnames=columns, lineterminator="\n")
        writer.writeheader()
        writer.writerows(results + failed)
    with (args.out/"commands.csv").open("w") as stream:
        for i, row in enumerate(results):
            lines = (args.out/row["case"]/"commands.csv").read_text().splitlines(True)
            stream.writelines(lines if i == 0 else lines[1:])
    print(f"{sum(r['status']=='PASS' for r in results)} passed, "
          f"{sum(r['status']=='RTL_GOLDEN_DIFF' for r in results)} reproduced RTL discrepancies, "
          f"{sum(r['status']=='RTL_GEMM_PATH' for r in results)} PE mode probes, "
          f"{len(failed)} regression failures. Output in {args.out}")
    return int(bool(failed) or (args.strict and any(r["status"] != "PASS" for r in results)))


if __name__ == "__main__":
    sys.exit(main())
