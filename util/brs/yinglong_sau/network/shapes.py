#!/usr/bin/env python3
"""Sample legal INT8 layer shapes, checking every output on both gem5 backends."""
import argparse
import json
import random
import subprocess
from pathlib import Path

from model import HERE, cases, check, run
from regress import save_csv, capture_source, compare
from compare import differences, check_boot, collect, PERIOD_PS
from verify import fingerprint


def sample(index):
    seed = 20261219 + index
    rng = random.Random(seed)
    kind = ('gemm', 'conv', 'dw', 'pw')[index%4]
    if kind == 'gemm':
        m, n = rng.choice((32, 64, 96)), rng.choice((32, 64))
        k = rng.randint(1, min(28, (64000-2*m*n)//((m+n)*32))) * 32
        shape = (m, k, n)
        tensors = cases.matrix(kind, shape, seed)
    else:
        h, w = rng.randint(1, 4), rng.choice((32, 64))
        k = 1 if kind == 'pw' else rng.choice((3, 5, 7))
        c = rng.choice((32, 64, 96)) if kind == 'pw' else rng.randint(1, 8)
        stride = 2 if kind != 'pw' and w == 64 and rng.randrange(2) else 1
        shape = (k, c, h, w, stride)
        tensors = cases.convolution(kind, shape, seed)
    return f'{kind}_{seed}', shape, tensors


def record(v):
    check(v['boot'].get('dma'), 'Missing ROM DMA')
    return dict(image=v['sha256'], cycles=v['mcycle'], status=v['to_status'],
                start=v['events']['start'], done=v['events']['done'],
                boot=fingerprint([v['boot'], v['boot_mcycle'], v['boot_btb_index']]),
                events={k: fingerprint(x) for k, x in v['events'].items()})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--gem5', type=Path, default=run.GEM5/'build/SAU/gem5.fast')
    parser.add_argument('--out', type=Path, default=run.GEM5/'build/network_shapes')
    parser.add_argument('--rtl', type=Path, default=run.RTL)
    parser.add_argument('--count', type=int, default=32)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--recompile', action='store_true')
    mode.add_argument('--waves', type=Path)
    mode.add_argument('--rtl-build', type=Path)
    args = parser.parse_args()
    for key in ('out','gem5','rtl'):
        setattr(args, key, getattr(args, key).resolve())
    capture = args.rtl_build or args.waves
    if args.waves and args.waves.resolve() == args.out:
        parser.error('Use a separate output directory for wave replay')
    if args.count < 1 or (args.count > 32 and not (args.recompile or capture)):
        parser.error('Use a positive count. More than 32 cases require --recompile.')
    args.out.mkdir(parents=True, exist_ok=True)
    fixtures = {} if capture else json.loads((HERE/'reference/shapes.json').read_text())
    commands = []
    rows = []
    failed = []
    for i in range(args.count):
        name, shape, tensors = sample(i)
        try:
            d = run.case_output(args, name)
            paired = bool(capture) or i < 32
            text = None if args.recompile or capture else fixtures[name]['text_hex']
            cases.build(name, d, args.rtl, text, tensors)
            digest = cases.digest(d)
            if capture:
                src = capture_source(args, d)
                ref = collect(src, rtl=True)
                fixtures[name] = dict(text_hex=(d/'text.bin').read_bytes().hex(),
                                      record=record(ref), entry_ps=ref['entry_ps'])
            if paired:
                check(digest == fixtures[name]['record']['image'], 'Image changed')
            first = run.simulate(args, d, 'timing-baseline')
            second = run.simulate(args, d, 'timing')
            check_boot(first, second)
            check(not list(differences(first, second)), 'Backends disagree')
            if paired:
                fixture = fixtures[name]
                for actual in (first, second):
                    compare(fixture['record'], record(actual))
                ref = fixture['record']
                for j, (a, b) in enumerate(zip(ref['start'], ref['done'])):
                    commands.append([name, j, a, b, b-a, fixture['entry_ps']+a*PERIOD_PS,
                                     fixture['entry_ps']+b*PERIOD_PS])
            rows.append([name,'x'.join(map(str,shape)),len(first['events']['start']),
                         first['output_bytes'],first['mcycle'],'RTL+gem5' if paired else 'gem5',digest])
            print('PASS', *rows[-1][:-1], flush=True)
        except (OSError, ValueError, KeyError, subprocess.SubprocessError) as err:
            print('FAIL', name, shape, err, flush=True)
            failed.append((name, str(err)))
    save_csv(args.out/'shapes.csv', ['case','shape','commands','bytes','mcycle','platform','image_sha256'], rows)
    (args.out/'failures.json').write_text(json.dumps(failed)+'\n')
    save_csv(args.out/'commands.csv', ['case','index','start','done','cycles',
             'rtl_start_ps','rtl_done_ps'], commands)
    if capture and not failed:
        (args.out/'shapes.json').write_text(json.dumps(fixtures, sort_keys=True)+'\n')
    return int(bool(failed))


if __name__ == '__main__':
    raise SystemExit(main())
