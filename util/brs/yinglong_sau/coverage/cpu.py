"""Check CPU-visible events and the 17 SAU FSMs against captured RTL."""
import argparse
from collections import Counter, defaultdict
import csv
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import cases
import run
from compare import PERIOD_PS, check

# Deliberately separate from the default suite and its reference images.
MATRIX = {'fsm_a1': (32, 32, 96), 'fsm_a2': (32, 64, 96),
          'fsm_b1': (96, 32, 32), 'fsm_queue': (64, 64, 64)}
CONV = {'fsm_conv': (3, 1, 1, 96, 1)}
DUT = 'top_sau_regress_tb.u_dut.u_dut_kui.SAU_1_inst.'
FIELDS = ['scheduler_inst.cur_state', 'scheduler_inst.cur_ins_state',
          'register_addr_inst.state', 'mem_addr_inst.state',
          'u_register_file_test.state', 'u_feeder.cur_out_state',
          'u_register_file_out.register_addr_inst.state',
          'u_trans2sa_top.update_state', 'u_register_file_out.register_out_state']
FIELDS += [f'u_trans2sa_top.u_SA_TOP.MACRO_ROW_INST[{r}].u_macro_row.state'
           for r in range(8)]
PINS = {DUT + field: i for i, field in enumerate(FIELDS)}


def event_hash(data):
    # Include all semantic events checked by compare.collect, including ROM,
    # DMA, CPU fetch, CSR/DBus handshakes, input reads and the full output.
    raw = {k: v for k, v in data.items() if k not in ('text_hex', 'entry_ps')}
    return hashlib.sha256(json.dumps(raw, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def trace(path, starts, ends):
    changes = defaultdict(list)
    with path.open() as f:
        for row in csv.DictReader(f):
            if row['signal'] in PINS:
                changes[int(row['time'])].append((PINS[row['signal']], row['value']))
    events = iter(sorted(changes.items()))
    t, values = next(events)
    state = ['x'] * len(FIELDS)
    frames = []
    for j, (start, end) in enumerate(zip(starts, ends)):
        stop = end + 3 * PERIOD_PS
        if j+1 < len(starts):
            stop = min(stop, starts[j+1])
        block = []
        for i, ps in enumerate(range(start, stop, PERIOD_PS)):
            while t < ps:  # pre-edge, before RTL nonblocking updates
                for k, value in values:
                    state[k] = value
                t, values = next(events, (stop + 10**12, []))
            code = ''.join(str(int(bits, 2)) for bits in state)
            check(len(code) == len(FIELDS), 'invalid FSM encoding')
            if not block or block[-1][1] != code:
                block.append([i, code])
        frames.append(dict(start_ps=start, done_ps=end, ticks=i+1, changes=block))
    return frames


def capture(args, name):
    folder = args.out/name
    cases.build(name, folder, args.rtl)
    ref = run.capture(args, name, folder)
    check(ref['errors'] == 0, name + ' RTL arithmetic failed')
    probe = args.rtl/'tools/npi_fsdb_probe/npi_fsdb_probe'
    with (folder/'fsm_probe.log').open('w') as log:
        subprocess.run([str(probe), '--max-scopes', '1', '--max-signals', '1',
                        '--csv', 'fsm.csv', 'wave.fsdb', *PINS], cwd=folder,
                       stdout=log, stderr=subprocess.STDOUT, check=True)
    times = [[ref['entry_ps'] + i*PERIOD_PS for i in ref['events'][key]]
             for key in ('start', 'done')]
    return dict(text_hex=ref['text_hex'], sha256=ref['sha256'],
                events=event_hash(ref), frames=trace(folder/'fsm.csv', *times))


def replay(folder, exe, frames):
    inputs, starts, ends = [], [], []
    fields = 'edge csr_we csr_re csr_addr csr_wdata response rdata_hex'.split()
    with (folder/'timing-baseline/bus.csv').open() as f:
        for row in csv.DictReader(f):
            edge = int(row['edge'])
            if row['start'] == '1':
                starts.append(edge)
            if row['done'] == '1':
                ends.append(edge)
            inputs.append(' '.join(row[k] for k in fields))
            if len(ends) == len(frames) and edge >= ends[-1]+2:
                break
    output = subprocess.check_output([str(exe)], input=('\n'.join(inputs)+'\n').encode())
    samples = {}
    for line in output.splitlines():
        edge, start, end, *states = map(int, line.split())
        samples[edge] = (start, end, ''.join(map(str, states)))
    check(len(starts) == len(ends) == len(frames), 'wrong command count')
    check(starts == [i for i, s in samples.items() if s[0]], 'replay start mismatch')
    check(ends == [i for i, s in samples.items() if s[1]], 'replay done mismatch')
    counts = Counter()
    for j, (a, b, ref) in enumerate(zip(starts, ends, frames)):
        check((b-a)*PERIOD_PS == ref['done_ps']-ref['start_ps'], 'duration mismatch')
        stop = min(b+3, starts[j+1]) if j+1 < len(starts) else b+3
        check(ref['ticks'] == stop-a, 'truncated command window')
        changes = dict(ref['changes'])
        previous = None
        for i in range(stop-a):
            expected = changes.get(i, previous)
            actual = samples[a+i][2]
            check(actual == expected, f'{folder.name} cmd {j+1} +{i} RTL={expected} gem5={actual}')
            if previous:
                for k, (x, y) in enumerate(zip(previous, actual)):
                    if x != y:
                        counts[k, x+y] += 1
            previous = actual
    return counts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--rtl', type=Path, default=run.RTL)
    parser.add_argument('--gem5', type=Path, default=run.GEM5/'build/SAU/gem5.fast')
    parser.add_argument('--rtl-build', type=Path, help='recapture with VCS, 64 KiB per bank')
    args = parser.parse_args()
    for key in ('out', 'rtl', 'gem5', 'rtl_build'):
        if getattr(args, key):
            setattr(args, key, getattr(args, key).resolve())
    args.waves = None
    cases.MATRICES.update(MATRIX)
    cases.CONVS.update(CONV)
    fresh = bool(args.rtl_build)
    if fresh:
        os.environ['SAU_PROBE_STATES'] = '1'
    refs = {} if fresh else json.loads((HERE/'cpu_ref.json').read_text())
    rows = []
    total = Counter()
    for name in [*MATRIX, *CONV]:
        folder = args.out/name
        if fresh:
            refs[name] = capture(args, name)
        else:
            cases.build(name, folder, args.rtl, refs[name]['text_hex'])
        ref = refs[name]
        check(cases.digest(folder) == ref['sha256'], name + ' firmware differs')
        observed = run.simulate(args, folder, 'timing-baseline')
        check(event_hash(observed) == ref['events'], name + ' CPU/SAU event digest mismatch')
        counts = replay(folder, args.out/'replay', ref['frames'])
        total.update(counts)
        row = [name, len(ref['frames']), observed['mcycle'], counts[0, '46'],
               counts[0, '05'], counts[0, '15'], *[counts[i, '02'] for i in range(9, 17)]]
        rows.append(row)
        print(name, 'CPU + 17 FSMs MATCH', row[1:])
    # Require positive controls, never require an unobserved edge to stay absent.
    check(total[0, '46'] and total[0, '16'], 'missing scheduler controls')
    check(all(total[r, '01'] and total[r, '12'] for r in range(9, 17)),
          'missing row controls')
    with (args.out/'cpu.csv').open('w') as f:
        w = csv.writer(f, lineterminator='\n')
        w.writerow(['case', 'commands', 'mcycle', '46', '05', '15',
                    *[f'row{i}_02' for i in range(8)]])
        w.writerows(rows)
    if fresh:
        (args.out/'cpu_ref.json').write_text(json.dumps(refs, sort_keys=True)+'\n')


if __name__ == '__main__':
    main()
