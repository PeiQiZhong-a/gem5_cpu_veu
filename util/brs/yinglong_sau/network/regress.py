#!/usr/bin/env python3
"""Check a CPU-driven classifier and chained GEMMs against RTL and scalar math."""
import argparse
import csv
import json
import subprocess
from pathlib import Path

from model import HERE, build, cases, check, run
from verify import observe
from compare import PERIOD_PS

# (seed, height, rounds). A zero height selects the GEMM stress firmware.
PRESETS = {'cnn': (17, 3, 1), 'repeat': (24, 1, 3), 'gemm1000': (17, 0, 1000),
           'trained': (101, 2, 3)}


def save_csv(path, header, rows):
    with path.open('w', newline='') as stream:
        writer = csv.writer(stream, lineterminator='\n')
        writer.writerow(header)
        writer.writerows(rows)


def compare(reference, actual):
    check(reference.keys() == actual.keys(), 'Incomplete RTL record')
    check(reference['events'].keys() == actual['events'].keys(), 'Incomplete RTL event groups')
    for key in reference:
        if key == 'events':
            for signal, digest in reference[key].items():
                check(digest == actual[key][signal], 'Event stream differs: '+signal)
        elif key in ('start', 'done'):
            check(len(reference[key]) == len(actual[key]), 'Wrong number of commands')
            for i, (a, b) in enumerate(zip(reference[key], actual[key])):
                check(a == b, f'{key} command {i}: expected {a}, observed {b}')
        else:
            check(reference[key] == actual[key], f'Mismatch in {key}')


def capture_source(args, d):
    """Acquire the probe CSV or validate a previously sampled firmware pair."""
    if args.rtl_build:
        src = d
        subprocess.run(['bash', str(HERE.parent/'rtl.sh'), str(d), str(args.rtl_build),
                        str(args.rtl/'tools/npi_fsdb_probe/npi_fsdb_probe')],
                       check=True, timeout=900)
    else:
        src = args.waves/d.name
        check(src.resolve() != d.resolve(), 'Keep the wave source and output separate')
        check(cases.digest(src) == cases.digest(d), 'Wave image mismatch')
    check('TEST PASSED' in (src/'rtl.log').read_text(), 'RTL testbench failed')
    check('extracted signals=39 requested=39' in (src/'probe.log').read_text(),
          'Expected the complete 39-signal trace')
    return src


def test(args, preset, seed, pattern, sweep=False):
    _, height, rounds = PRESETS[preset]
    name = f'{preset}_{pattern}_{seed}' if sweep else preset
    d = run.case_output(args, name)
    capture = args.rtl_build or args.waves
    # The four extremes and seeds 100..115 have mandatory RTL fixtures.
    paired = bool(capture) or not sweep or seed < 116
    text = None
    if not capture:
        source = name if paired else preset
        fixture = json.loads((HERE/'reference'/(source+'.json')).read_text())
        if not args.recompile:
            text = fixture['text_hex']
    addr, expected = build(d, args.rtl, seed, height, rounds, pattern, text)
    if capture:
        src = capture_source(args, d)
        ref, _, entry = observe(src, addr, expected, height, rtl=True)
        fixture = dict(record=ref, entry_ps=entry, text_hex=(d/'text.bin').read_bytes().hex())
        target = args.out/'reference'
        target.mkdir(exist_ok=True)
        (target/(name+'.json')).write_text(json.dumps(fixture, sort_keys=True)+'\n')
    if paired:
        check(fixture['record']['image'] == cases.digest(d), 'Image differs from RTL')
    baseline = None
    for backend in ('timing-baseline', 'timing'):
        run.execute(args, d, backend)
        actual, layers, _ = observe(d, addr, expected, height, trace=backend+'/bus.csv')
        if paired:
            compare(fixture['record'], actual)
        if baseline is not None:
            compare(baseline, actual)
        baseline = actual
    save_csv(d/'layers.csv', ['round', 'tensor', 'commands', 'first', 'last', 'bytes'], layers)
    entry = fixture['entry_ps'] if paired else None
    commands = [[i, a, b, b-a, entry+a*PERIOD_PS if paired else '',
                 entry+b*PERIOD_PS if paired else '']
                for i, (a, b) in enumerate(zip(actual['start'], actual['done']))]
    save_csv(d/'commands.csv', ['index','start','done','cycles','rtl_start_ps','rtl_done_ps'], commands)
    return [name, seed, pattern, height, rounds, len(commands), '/'.join(map(str,actual['cycles'])),
            '/'.join(map(str,actual['labels'])), actual['status'], 'RTL+gem5' if paired else 'gem5',
            actual['image']]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--gem5', type=Path, default=run.GEM5/'build/SAU/gem5.fast')
    parser.add_argument('--rtl', type=Path, default=run.RTL)
    parser.add_argument('--out', type=Path)
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--rtl-build', type=Path)
    group.add_argument('--waves', type=Path)
    group.add_argument('--recompile', action='store_true')
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument('--case', nargs='+', choices=list(PRESETS))
    selection.add_argument('--sweep', type=int, help='Random CNN seeds plus four extremes')
    args = parser.parse_args()
    if args.out is None:
        args.out = run.GEM5/'build'/('network_sweep' if args.sweep is not None else 'network_regress')
    for key in ('gem5','rtl','out','rtl_build','waves'):
        if getattr(args, key):
            setattr(args, key, getattr(args, key).resolve())
    if args.sweep is not None:
        if args.sweep < 0:
            parser.error('Negative sweep size')
        tests = [('cnn', 17, p, True) for p in ('zero','min','max','alternating')]
        tests += [('cnn' if i%2 == 0 else 'repeat', 100+i, 'random', True)
                  for i in range(args.sweep)]
    else:
        tests = [(k, PRESETS[k][0], 'trained' if k == 'trained' else 'random', False) for k in args.case or PRESETS]
    if args.waves == args.out:
        parser.error('Use a separate output directory for wave replay')
    args.out.mkdir(parents=True, exist_ok=True)
    rows, failed = [], []
    for job in tests:
        try:
            row = test(args, *job)
            rows.append(row)
            print('PASS', *row[:-1], flush=True)
        except (ValueError, KeyError, OSError, subprocess.SubprocessError) as err:
            failed.append((job, str(err)))
            print('FAIL', job, err, flush=True)
    save_csv(args.out/'summary.csv', ['case','seed','input','height','rounds','commands',
             'mcycle','labels','to_status','platform','image_sha256'], rows)
    if args.sweep is not None:
        with (args.out/'commands.csv').open('w', newline='') as stream:
            writer = csv.writer(stream, lineterminator='\n')
            writer.writerow(['case','index','start','done','cycles','rtl_start_ps','rtl_done_ps'])
            for row in rows:
                with (args.out/row[0]/'commands.csv').open() as commands:
                    reader = csv.reader(commands)
                    next(reader)
                    writer.writerows([row[0]] + r for r in reader)
    (args.out/'failures.json').write_text(json.dumps(failed)+'\n')
    return int(bool(failed))


if __name__ == '__main__':
    raise SystemExit(main())
