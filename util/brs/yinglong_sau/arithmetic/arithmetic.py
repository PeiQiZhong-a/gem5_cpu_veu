#!/usr/bin/env python3
"""Check two software decompositions of the original four direct CSR cases."""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import cases
import run
from balanced import generate_balanced

TESTS = (*cases.DIAGNOSTICS, "full_range")
from compare import check, capture_events, STATUS, PERIOD_PS


def unpack8(data):
    return struct.unpack(f'{len(data)}b', data)


def generate(name):
    """Recover exactly the original logical operands from their direct layouts."""
    if name == 'full_range':
        return generate_balanced(cases)
    _, _, h, v, _, ref = cases.matrix(name)
    wide = name.startswith('wide')
    h8, v8 = unpack8(h), unpack8(v)
    if wide:
        a = [int.from_bytes(bytes([h[k*64+31-i], h[k*64+63-i]]), 'little', signed=True)
             for i in range(32) for k in range(16)]
        b = [v8[64*k+j] for k in range(16) for j in range(32)]
        expected = cases.signed16(cases.quantize(sum(a[i*16+k]*b[k*32+j]
                                  for k in range(16)), True)
                                  for i in range(32) for j in range(32))
        planes, products = bytearray(), bytearray()
        for d in range(8):
            p = [(a[i*16+k] >> (2*d)) & (3 if d < 7 else -1) if k < 16 else 0
                 for i in range(32) for k in range(32)]
            block = [sum(p[i*32+k]*b[k*32+j] for k in range(16))
                     for i in range(32) for j in range(32)]
            check(min(block) >= -128 and max(block) <= 127, 'INT8 intermediate would saturate')
            planes.extend(cases.signed8(p))
            products.extend(cases.signed8(block))
        left, right = cases.signed16(a), cases.signed8(b)+bytes(512)
        source = 'split.inc'
        temp = bytes(16384)
    else:
        a = [v8[32*k+31-i] for i in range(32) for k in range(32)]
        b = [h8[32*(31-j)+k] for j in range(32) for k in range(32)]
        expected = cases.signed8(cases.quantize(sum(a[i*32+k]*b[j*32+k]
                                 for k in range(32))) for i in range(32) for j in range(32))
        left, right = cases.signed8(a), cases.signed8(b)
        source = 'transpose.inc'
        temp = bytes(1024)
        planes = cases.signed8(b[j*32+k] for k in range(32) for j in range(32))
        products = expected
    check(expected == ref, 'Original mathematical reference changed')
    tensors = cases.MAT, (HERE/source).read_text(), left, right, temp, ref
    return tensors, bytes(planes), bytes(products)


def fingerprint(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def observe(folder, spec, rtl=False, backend='timing-baseline'):
    tensors, planes, products = spec
    _, _, a, b, _, gold = tensors
    wide = len(gold) == 2048
    full = not planes
    count = len(products)//1024
    base = cases.BASE
    temp = base+len(a)+len(b)
    counter = base+len((folder/'dmem.bin').read_bytes())
    out = counter-len(gold)
    prod = temp+len(planes) if wide else out
    ev, ts = capture_events(folder, rtl=rtl, trace=backend+'/bus.csv')
    check(ts['boot'] and ts['boot']['dma'], 'Incomplete boot')
    check(len(ev['start']) == len(ev['done']) == count, 'Wrong command count')
    check(len(ev['writes']) == 32*count and len(ev['reads']) == 64*count,
          'Wrong number of SRAM beats')
    # Verify inputs, CPU-produced intermediate tensors, and each output tile.
    for j, (start, end) in enumerate(zip(ev['start'], ev['done'])):
        check(start < end, 'Bad command timing')
        for i, (cycle, addr, payload) in enumerate(ev['reads'][64*j:64*(j+1)]):
            src = temp+1024*j if wide else base
            weight = base+len(a) if wide else temp
            if full:
                src = base + (j//3)*1024
                weight = base+len(a)+(j%3)*1024
                data = a if i < 32 else b
                shift = j//3 if i < 32 else j%3
                data = data[1024*shift:1024*(shift+1)]
            else:
                data = (planes if wide else a) if i < 32 else (b if wide else planes)
                if wide and i < 32:
                    data = data[1024*j:1024*j+1024]
            offset = (i%32)*32
            check(start <= cycle <= end and addr == (src if i < 32 else weight)+offset and
                  bytes.fromhex(payload)[::-1] == data[offset:offset+32], f'Incorrect SRAM input at +{cycle}')
        for i, (cycle, addr, mask, payload) in enumerate(ev['writes'][32*j:32*(j+1)]):
            offset = j*1024+i*32
            check(start <= cycle <= end and addr == prod+offset and mask == 0xffffffff and
                  bytes.fromhex(payload)[::-1] == products[offset:offset+32],
                  f'Incorrect SAU output at +{cycle}')

    stores, loads, metrics = {}, [], []
    for item in ev['dbus']:
        t, addr, mask, value = item
        if not mask:
            if base <= addr < counter:
                loads.append((t, addr))
            continue
        # Ignore only the disabled byte lanes of the CPU bus.
        item[3] &= sum(255 << (8*k) for k in range(4) if mask & (1 << k))
        if addr in (counter, counter+4, STATUS):
            check(mask == 15, 'Partial metric')
            metrics.append(item)
        elif base <= addr < base+0x2f000:
            width = 2 if wide and out <= addr < counter else 1
            check(mask == (2**width-1) << (addr%4), f'Bad CPU write mask at +{t}')
            check(addr not in stores, f'Duplicate CPU write at +{t}')
            stores[addr] = (t, item[3] >> (8*(addr%4)))
    check(len(metrics) == 3 and metrics[0][1] == counter and metrics[0][3] > 0 and
          metrics[1][1:] == [counter+4, 15, 0] and metrics[2][1:] == [STATUS, 15, 2],
          'Unexpected CPU status or error count')
    for i, byte in enumerate(planes):
        if wide and i%32 >= 16:
            continue  # Read as zero by the SAU, initialized by DMA.
        t, val = stores.pop(temp+i, (None, None))
        check(val == byte and t < ev['start'][0], f'Bad CPU input transform at byte {i}')
    if wide:
        for i in range(0, len(gold), 2):
            t, val = stores.pop(out+i, (None, None))
            check(val == int.from_bytes(gold[i:i+2], 'little') and
                  ev['done'][-1] < t < metrics[0][0], f'Bad INT16 result at byte {i}')
    check(not stores, 'Unexpected CPU stores')
    expected = list(range(base, base+len(a), 2)) if wide else list(range(base+len(a), temp))
    if full:
        expected = []
    if wide:
        expected.extend(prod + d*1024+i for i in range(1024) for d in reversed(range(count)))
    for i in range(len(gold)):
        expected.extend((out+i, out-len(gold)+i))
    check([a for _,a in loads] == expected, 'CPU data access/order mismatch')
    check(ev['done'][-1] < metrics[0][0] < loads[-2*len(gold)][0]
          < loads[-1][0] < metrics[1][0] < metrics[2][0], 'CPU verification order')
    row = dict(image=cases.digest(folder), mcycle=metrics[0][3], to_status=metrics[-1][0],
               start=ev['start'], done=ev['done'], output_bytes=len(gold),
               boot=fingerprint({k:v for k,v in ts.items() if k!='entry_ps'}),
               events={k:fingerprint(v) for k,v in ev.items()})
    return row, ts.get('entry_ps')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--gem5', type=Path, default=run.GEM5/'build/SAU/gem5.fast')
    parser.add_argument('--rtl', type=Path, default=run.RTL)
    parser.add_argument('--out', type=Path, default=run.GEM5/'build/extra_arithmetic/replay')
    parser.add_argument('--case', nargs='+', choices=TESTS, default=TESTS)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--rtl-build', type=Path, help='Run live VCS and npi_fsdb_probe')
    modes.add_argument('--waves', type=Path, help='Read a previously captured set of RTL cases')
    modes.add_argument('--recompile', action='store_true', help='Recompile before offline replay')
    args = parser.parse_args()
    for key in ('gem5', 'rtl', 'out', 'rtl_build', 'waves'):
        if getattr(args,key):
            setattr(args,key,getattr(args,key).resolve())
    live = bool(args.rtl_build or args.waves)
    summaries, commands = [], []
    if args.waves == args.out:
        parser.error('Use a separate output directory for wave replay')
    if args.out == HERE or HERE in args.out.parents:
        parser.error('Select an output directory outside the source tree.')
    args.out.mkdir(parents=True, exist_ok=True)
    if live:
        (args.out/'reference').mkdir(exist_ok=True)
    for name in args.case:
        d = run.case_output(args, name)
        spec = generate(name)
        ref_file = name+'.json'
        text = None
        if not live:
            reference = json.loads((HERE/'reference'/ref_file).read_text())
            if not args.recompile:
                text = reference['text_hex']
        cases.build(name, d, args.rtl, text, spec[0])
        if live:
            src = d if args.rtl_build else args.waves/name
            if args.rtl_build:
                subprocess.run(['bash',str(HERE.parent/'rtl.sh'),str(d),str(args.rtl_build),
                                str(args.rtl/'tools/npi_fsdb_probe/npi_fsdb_probe')],
                               check=True, timeout=900)
            check(cases.digest(src) == cases.digest(d), 'RTL and gem5 images differ')
            check('TEST PASSED' in (src/'rtl.log').read_text(), 'RTL testbench did not pass')
            observed, entry = observe(src, spec, rtl=True)
            reference = dict(record=observed, entry_ps=entry, text_hex=(d/'text.bin').read_bytes().hex())
        ref = reference['record']
        check(cases.digest(d) == ref['image'], name+' firmware image differs')
        counts = []
        for backend in ('timing-baseline', 'timing'):
            run.execute(args, d, backend)
            got, _ = observe(d, spec, backend=backend)
            check(ref.keys() == got.keys(), 'Incomplete RTL record')
            check(ref['events'].keys() == got['events'].keys(), 'Incomplete RTL event groups')
            for k in ref:
                if k == 'events':
                    for key in ref[k]:
                        check(got[k][key] == ref[k][key], f'{name} {backend} mismatch: {key}')
                else:
                    check(got[k] == ref[k], f'{name} {backend} mismatch: {k}')
            counts.append(got['mcycle'])
        if live:
            (args.out/'reference'/ref_file).write_text(json.dumps(reference,sort_keys=True)+'\n')
        for i, (a,b) in enumerate(zip(ref['start'], ref['done'])):
            commands.append([name,i,a,b,b-a,reference['entry_ps']+a*PERIOD_PS,
                             reference['entry_ps']+b*PERIOD_PS])
        method = ('balanced' if name == 'full_range' else
                  'split' if name.startswith('wide') else 'transpose')
        summaries.append([name,method,
                          ref['output_bytes'],len(ref['start']),ref['mcycle'],*counts,
                          ref['to_status'],ref['image']])
        print('PASS',*summaries[-1][:-1],flush=True)
    for fname, header, rows in [
            ('summary.csv', 'case,method,bytes,commands,rtl_mcycle,baseline_mcycle,timing_mcycle,to_status,image_sha256', summaries),
            ('commands.csv', 'case,index,start,done,cycles,rtl_start_ps,rtl_done_ps', commands)]:
        with (args.out/fname).open('w',newline='') as stream:
            writer = csv.writer(stream,lineterminator='\n')
            writer.writerow(header.split(','))
            writer.writerows(rows)


if __name__ == '__main__':
    main()
