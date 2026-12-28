"""Real CPU-driven SAU GEMM -> VEU residual add -> SAU GEMM."""
import argparse
import csv
import hashlib
import json
import random
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import cases
import run
from compare import check, capture_events, rtl_edges, ENTRY, PERIOD_PS, STATUS


def build(folder, rtl, text_hex=None):
    rng = random.Random(1222)
    x, w1, residual, w2 = [[rng.randint(-4, 4) for _ in range(1024)] for _ in range(4)]

    def product(a, b):
        return [cases.quantize(sum(a[32*i+k]*b[32*k+j] for k in range(32)), shift=3)
                for i in range(32) for j in range(32)]
    first = product(x, w1)
    added = [a+b for a, b in zip(first, residual)]
    output = product(added, w2)
    folder.mkdir(parents=True, exist_ok=True)
    (folder/'firmware.cc').write_bytes((HERE/'firmware.cc').read_bytes())
    cases.write_images(folder, rtl, cases.signed8(x+w1+residual+w2+output), 1024, text_hex)
    return list(map(cases.signed8, [first, residual, added, output]))


def simulate(folder, gem5, backend, trace):
    out = folder/backend
    out.mkdir(exist_ok=True)
    # main creates a private trace directory for each run. Stage all three
    # traces there so a missing file cannot reuse an earlier backend result.
    bus, veu = trace.with_name('bus.csv'), trace.with_name('veu.csv')
    traces = (trace, bus, veu)
    check(not any(path.exists() for path in traces), 'Expected a fresh trace directory')
    command = [str(gem5), '--outdir='+str(out), str(run.GEM5/'configs/brs/run_pipeline_mini.py'),
               '--mem-system', 'rtl-dut-kui-tb', '--sau-model', backend, '--no-icache',
               '--imem-image', 'imem.bin', '--dmem-image', 'dmem.bin', '--yinglong-boot',
               '--max-cycles', '200000', '--sau-trace', str(bus), '--veu-model', 'timing',
               '--veu-timing-profile', str(run.GEM5/'configs/brs/veu_timing_profile.csv'),
               '--cycle-trace', str(trace), '--veu-cycle-trace', str(veu)]
    with (out/'gem5.log').open('w') as log:
        subprocess.run(command, cwd=folder, stdout=subprocess.DEVNULL, stderr=log, check=True)
    for path in traces:
        check(path.is_file() and path.stat().st_size > 0,
              f'{backend} missing or empty gem5 trace: {path.name}')
    for path in (bus, veu):
        path.replace(out/path.name)


def rtl_vector(folder):
    rows = rtl_edges(folder/'veu_wave.csv.gz')
    entry = next(r for r in rows if r['ibus_req'] and r['ibus_addr'] == ENTRY)
    vector = dict(start=[], done=[], csr=[], reads=[], writes=[])
    pending = {}
    for row in rows:
        t = row['edge'] - entry['edge']
        for event in ('start', 'done'):
            if row['veu_crossbar_'+event]:
                vector[event].append(t)
        if row['csr_ready_veu'] and (row['csr_we'] or row['csr_re']) and 0x100 <= row['csr_addr'] <= 0x107:
            vector['csr'].append([t]+[row['csr_'+k] for k in
                ('addr', 'we', 're', 'write_type', 'wdata', 'vestart', 'rdata_veu')])
        if t in pending:
            vector['reads'].append([t-3, pending.pop(t), '%064x' % row['veu_sram_rdata']])
        if row['veu_sram_enable']:
            addr, mask = row['veu_sram_addr'], row['veu_sram_wstrb']
            if mask:
                vector['writes'].append([t, addr, mask, '%064x' % row['veu_sram_wdata']])
            else:
                pending[t+3] = addr
    check(not pending, 'Missing RTL VEU response')
    return vector


def gem_vector(folder, trace):
    # The cycle trace is the pre-NBA bus view. TimingVeu::clock() runs at
    # the closing edge. New requests and lock changes appear next edge.
    vector = dict(start=[], done=[], csr=[], reads=[], writes=[])
    origin = None
    requests, replies, accepted = [], [], []
    with trace.open() as stream:
        for line in stream:
            if line.startswith('#'):
                continue
            if origin is not None and not any(token in line for token in
                    ('veu_req=1', 'hc_req=1', 'veu_rresp=1', 'veu_sram_accept=1', 'veu_sram_drop=1')):
                continue
            fields = dict(item.split('=', 1) for item in line.split())
            if origin is None:
                if fields['ibus_req'] == '1' and int(fields['ibus_addr'], 0) == ENTRY:
                    origin = int(fields['edge'])
                else:
                    continue
            t = int(fields['edge'])-origin
            check(fields['veu_sram_drop'] == '0', 'Dropped gem5 VEU request')
            if fields['veu_req'] == '1':
                requests.append([t, int(fields['veu_addr'], 0), int(fields['veu_write'])])
            if fields['veu_rresp'] == '1':
                replies.append(t)
            if fields['veu_sram_accept'] == '1':
                accepted.append(t)
            if fields['hc_req'] == fields['hc_valid'] == '1' and 0x100 <= int(fields['hc_addr'], 0) <= 0x107:
                vector['csr'].append([t]+[int(fields['hc_'+k], 0) for k in
                    ('addr', 'we', 're', 'write_type', 'wdata', 'vestart', 'rdata')])
    check(origin is not None, 'Missing application entry')
    check(accepted == [t+1 for t, a, w in requests], 'VEU SRAM acceptance')
    check(replies == [t+3 for t, a, w in requests if not w], 'VEU SRAM read response')
    issued, pending = [], {}
    op_starts, op_finishes = [], []
    with (folder/'veu.csv').open() as stream:
        for row in csv.DictReader(stream):
            event = row['event']
            t = int(row['cycle'])-origin+1
            addr = int(row['addr'], 0)
            if event in ('operation_start', 'operation_finish'):
                check(row['op'] == 'vadd' and row['requested_vlen'] == row['effective_vlen'] == '2048',
                      'Wrong VEU operation or vector length')
                if event == 'operation_start':
                    check('profile_id=rtl_vadd_c8' in row['detail'].split(';'), 'Wrong VEU profile')
                    op_starts.append(t)
                else:
                    op_finishes.append(t)
            elif event in ('lock_start','lock_finish'):
                vector['start' if event == 'lock_start' else 'done'].append(t)
            elif event == 'read_request':
                pending[row['transaction_id']] = (t, addr)
                issued.append([t, addr, 0])
            elif event == 'read_response':
                check(pending.pop(row['transaction_id']) == (t-4, addr), 'VEU request ID or timing')
                vector['reads'].append([t-4, addr, row['data']])
            elif event == 'write_request':
                vector['writes'].append([t, addr, int(row['wstrb'], 0), row['data']])
                issued.append([t, addr, 1])
    # The selected VADD profile acquires the crossbar one cycle after issue
    # and releases it on the operation's completion cycle.
    check([t+1 for t in op_starts] == vector['start'] and op_finishes == vector['done'],
          'Missing or mistimed VEU operation_start/finish')
    check(not pending and issued == requests, 'VEU bus and internal requests differ')
    return vector


def tensor(beats, base, expected, write=False):
    seen = set()
    for beat in beats:
        offset = beat[1]-base
        check(offset in range(0, len(expected), 32) and offset not in seen,
              f'Unexpected address {beat[1]:#x} at +{beat[0]}')
        if write:
            check(beat[2] == 0xffffffff, 'Partial tensor store')
        check(bytes.fromhex(beat[-1])[::-1] == expected[offset:offset+32],
              f'Tensor differs at {beat[1]:#x}, +{beat[0]}')
        seen.add(offset)
    check(len(seen)*32 == len(expected), 'Incomplete tensor at %#x' % base)


def verify(folder, tensors, sau, vector):
    first, residual, added, output = tensors
    raw = (folder/'dmem.bin').read_bytes()
    check(len(sau['start']) == len(sau['done']) == 2, 'Missing GEMM')
    check(len(vector['start']) == len(vector['done']) == 4, 'Missing VADD')
    check(len(sau['reads']) == 128 and len(sau['writes']) == 64, 'SAU transaction count')
    check(len(vector['reads']) == 64 and len(vector['writes']) == 32, 'VEU transaction count')
    tensor(sau['reads'][:64], 0x29120000, raw[:2048])
    tensor(sau['writes'][:32], 0x29130000, first, True)
    tensor(vector['reads'][::2], 0x29130000, first)
    tensor(vector['reads'][1::2], 0x29120800, residual)
    tensor(vector['writes'], 0x29140000, added, True)
    tensor(sau['reads'][64:96], 0x29140000, added)
    tensor(sau['reads'][96:], 0x29120c00, raw[3072:4096])
    tensor(sau['writes'][32:], 0x29130400, output, True)
    settings = [(0x104, 0x700), (0x106, 0xffffffff)]
    for i in range(0, 1024, 256):
        settings.extend([(0x105, 2048), (0x103, 0x29140000+i),
                         (0x101, ((0x29120800+i) << 32) | (0x29130000+i))])
    check([(r[1], r[5]) for r in vector['csr'] if r[2]] == settings,
          'Vector configuration or source addresses differ')
    check([r[1] for r in vector['csr'] if r[6]] == [0x101]*4, 'Missing VADD CSR')
    for i, (start, done) in enumerate(zip(vector['start'], vector['done'])):
        beats = vector['reads'][16*i:16*i+16] + vector['writes'][8*i:8*i+8]
        check(all(start <= r[0] <= done for r in beats), 'Transfer outside VADD window')
        flags = [r[-1] & 1 for r in vector['csr'] if r[1] == 0x100 and start <= r[0] <= done]
        check(1 in flags and flags[-1] == 0, 'VEU status did not transition to idle')
    starts = sau['start'][:1]+vector['start']+sau['start'][1:]
    ends = sau['done'][:1]+vector['done']+sau['done'][1:]
    check(all(a < b for a, b in zip(starts, ends)) and
          all(a < b for a, b in zip(ends, starts[1:])), 'Interleaved operations')
    dbus = [x for x in sau['dbus'] if x[1] < 0x2914f000 or x[1] == STATUS]
    counter = dbus[0]
    check(counter[1:3] == [0x29121400, 15] and counter[3] > 0 and counter[0] > ends[-1],
          'Missing CPU measurement')
    check([v[1:] for v in dbus[1:-2]] ==
          [[base+i, 0, 0] for i in range(1024) for base in (0x29130400, 0x29121000)],
          'Invalid CPU readback')
    check(dbus[-2][1:] == [0x29121404, 15, 0] and dbus[-1][1:] == [STATUS, 15, 2],
          'CPU error or no completion')
    return dict(mcycle=counter[3], to_status=dbus[-1][0], starts=starts, ends=ends)


def observe(folder, tensors, backend=None, trace=None):
    if backend is None:
        check('TEST PASSED' in (folder/'rtl.log').read_text(), 'RTL testbench failed')
        sau, boot = capture_events(folder, rtl=True)
        vector = rtl_vector(folder)
    else:
        sau, boot = capture_events(folder, trace=backend+'/bus.csv')
        vector = gem_vector(folder/backend, trace)
    result = verify(folder, tensors, sau, vector)
    entry = boot.pop('entry_ps', None)
    check(boot['boot']['dma'], 'Missing ROM DMA')
    result['image'] = cases.digest(folder)
    for group, values in [('boot', boot), ('sau', sau), ('veu', vector)]:
        for key, value in values.items():
            data = json.dumps(value, separators=(',', ':'), sort_keys=True).encode()
            result[group+'_'+key] = hashlib.sha256(data).hexdigest()
    return result, entry


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--gem5', type=Path, default=run.GEM5/'build/SAU/gem5.fast')
    parser.add_argument('--rtl', type=Path, default=run.RTL)
    parser.add_argument('--out', type=Path, default=run.GEM5/'build/extra_mixed/replay')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--rtl-build', type=Path)
    mode.add_argument('--waves', type=Path)
    mode.add_argument('--recompile', action='store_true')
    args = parser.parse_args()
    d, rtl = args.out.resolve(), args.rtl.resolve()
    if args.waves:
        check(args.waves.resolve() != d, 'Use a new output directory for wave replay')
    live = args.rtl_build or args.waves
    if live:
        text = None
    else:
        fixture = json.loads((HERE/'reference.json').read_text())
        text = None if args.recompile else fixture['text_hex']
    tensors = build(d, rtl, text)
    if live:
        src = d
        if args.rtl_build:
            probe = str(rtl/'tools/npi_fsdb_probe/npi_fsdb_probe')
            subprocess.run(['bash', str(HERE.parent/'rtl.sh'), str(d), str(args.rtl_build),
                            probe], check=True, timeout=600)
            subprocess.run(['bash', str(HERE/'probe.sh'), str(d), probe], check=True, timeout=120)
        else:
            src = args.waves.resolve()
            check(cases.digest(src) == cases.digest(d), 'RTL firmware mismatch')
        reference, entry = observe(src, tensors)
        fixture = dict(reference=reference, entry_ps=entry, text_hex=(d/'text.bin').read_bytes().hex())
    ref = fixture['reference']
    check(cases.digest(d) == ref['image'], 'Offline firmware or inputs changed')
    for backend in ('timing-baseline', 'timing'):
        with tempfile.TemporaryDirectory(dir=str(d)) as tmp:
            trace = Path(tmp)/'edges.log'
            simulate(d, args.gem5.resolve(), backend, trace)
            actual, _ = observe(d, tensors, backend, trace)
        check(actual.keys() == ref.keys(), 'Incomplete event reference')
        diff = [k for k, v in ref.items() if actual[k] != v]
        check(not diff, backend+' vs RTL mismatch: '+', '.join(diff))
    if live:
        (d/'reference.json').write_text(json.dumps(fixture, sort_keys=True, indent=2)+'\n')
    with (d/'commands.csv').open('w', newline='') as stream:
        writer = csv.writer(stream, lineterminator='\n')
        writer.writerow(['operator','start','done','duration','rtl_start_ps','rtl_done_ps'])
        for op, a, b in zip(['GEMM']+['VADD']*4+['GEMM'], ref['starts'], ref['ends']):
            writer.writerow([op,a,b,b-a,fixture['entry_ps']+a*PERIOD_PS,fixture['entry_ps']+b*PERIOD_PS])
    print('PASS mixed: GEMM -> VADD x4 -> GEMM, mcycle=%d status=%d' %
          (ref['mcycle'], ref['to_status']))


if __name__ == '__main__':
    main()
