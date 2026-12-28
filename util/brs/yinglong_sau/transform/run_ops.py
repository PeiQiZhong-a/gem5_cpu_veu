#!/usr/bin/env python3
"""Run 32x32 INT8 transpose/addition, controls and PE-mode diagnostics."""
import argparse
import csv
import gzip
import json
from pathlib import Path
import subprocess

from ops import HERE, MODES, REUSE, NAMES, cases, tensors
import run
from compare import check, check_boot, collect, differences, PERIOD_PS


def inspect(name, obs):
    events = obs['events']
    expected = {
        'transpose': [0x100100], 'add': [0x100211, 0x100011],
        **{n: [0x100000 | (m << 6)] for n, m in MODES.items()},
        **{n: [0x100011 | (m << 6)] for n, m in REUSE.items()}}
    controls = [v for t, addr, we, v in events['csr'] if we and addr == 0x206]
    check(controls == expected[name] and len(controls) == len(events['start']),
          'Unexpected MSET4 or command count')
    if name == 'add':
        check(events['done'][0] < events['start'][1] < events['writes'][0][0],
              'Retained partial sum must not write back')
    output = b''.join(bytes.fromhex(s)[::-1] for _, _, _, s in
                      sorted(events['writes'], key=lambda b: b[1]))
    probe = 'probe_' in name
    check(output == tensors('control' if probe else name)[-1],
          'Unexpected PE arithmetic or output order')
    check((obs['errors'] > 0) == probe, 'Unexpected CPU arithmetic status')
    return '/'.join(hex(v) for v in controls)


def evaluate(args, name):
    folder = run.case_output(args, name)
    probe = 'probe_' in name
    if args.rtl_build or args.waves:
        cases.build(name, folder, args.rtl, tensors=tensors(name))
        source = folder
        if args.waves:
            source = args.waves/name
            check(cases.digest(source) == cases.digest(folder), 'Capture image mismatch')
        else:
            subprocess.run(['bash', str(HERE.parent/'rtl.sh'), str(folder), str(args.rtl_build),
                            str(args.rtl/'tools/npi_fsdb_probe/npi_fsdb_probe')],
                           check=True, timeout=300)
        reference = collect(source, rtl=True, diagnostic=probe)
        inspect(name, reference)
        status = 'TEST FAILED' if probe else 'TEST PASSED'
        check(status in (source/'rtl.log').read_text(), 'Unexpected RTL status')
        reference['text_hex'] = (folder/'text.bin').read_bytes().hex()
        target = args.out/'reference'
        target.mkdir(exist_ok=True)
        with gzip.GzipFile(str(target/(name+'.json.gz')), 'wb', mtime=0) as stream:
            stream.write(json.dumps(reference, separators=(',', ':')).encode())
    else:
        with gzip.open(HERE/'reference'/(name+'.json.gz'), 'rt') as stream:
            reference = json.load(stream)
        text = None if args.recompile else reference['text_hex']
        cases.build(name, folder, args.rtl, text, tensors(name))
    check(cases.digest(folder) == reference['sha256'], 'Firmware image mismatch')
    controls = inspect(name, reference)
    counts = []
    for backend in ('timing-baseline', 'timing'):
        observed = run.simulate(args, folder, backend, diagnostic=probe)
        inspect(name, observed)
        check_boot(reference, observed)
        diff = list(differences(reference, observed))
        check(not diff, backend+' '+' | '.join(diff))
        counts.append(observed['mcycle'])
    events = reference['events']
    ps = reference['entry_ps']
    commands = [[name, i, a, b, b-a, ps+a*PERIOD_PS, ps+b*PERIOD_PS]
                for i, (a, b) in enumerate(zip(events['start'], events['done']), 1)]
    status = 'GEMM_INSTEAD' if probe else 'PASS'
    return [name, status, controls, len(commands), reference['mcycle'], *counts,
            reference['errors'], reference['output_bytes'], reference['sha256']], commands


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--gem5', type=Path, default=run.GEM5/'build/SAU/gem5.fast')
    parser.add_argument('--rtl', type=Path, default=run.RTL)
    parser.add_argument('--out', type=Path, default=run.GEM5/'build/extra_transform/replay')
    parser.add_argument('--case', nargs='+', choices=NAMES)
    parser.add_argument('--strict', action='store_true', help='Fail on expected PE discrepancies')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--rtl-build', type=Path)
    mode.add_argument('--waves', type=Path)
    mode.add_argument('--recompile', action='store_true')
    args = parser.parse_args()
    for key in ('gem5', 'rtl', 'out', 'rtl_build', 'waves'):
        if getattr(args, key):
            setattr(args, key, getattr(args, key).resolve())
    if args.waves == args.out:
        parser.error('Use a separate output directory for wave replay')
    args.out.mkdir(parents=True, exist_ok=True)
    failed = 0
    probes = 0
    with (args.out/'summary.csv').open('w', newline='') as f, \
            (args.out/'commands.csv').open('w', newline='') as g:
        sums = csv.writer(f, lineterminator='\n')
        cmds = csv.writer(g, lineterminator='\n')
        sums.writerow(['case','status','mset4','commands','rtl_mcycle','baseline_mcycle',
                       'timing_mcycle','operator_mismatch_bytes','bytes','image_sha256'])
        cmds.writerow(['case','index','start','done','duration','rtl_start_ps','rtl_done_ps'])
        for name in args.case or NAMES:
            try:
                summary, commands = evaluate(args, name)
                sums.writerow(summary)
                cmds.writerows(commands)
                probes += summary[1] != 'PASS'
                print(*summary[:-1], flush=True)
            except (ValueError, OSError, KeyError, subprocess.SubprocessError) as error:
                failed += 1
                print(name, 'FAIL', error, flush=True)
    return int(bool(failed or (args.strict and probes)))


if __name__ == '__main__':
    raise SystemExit(main())
