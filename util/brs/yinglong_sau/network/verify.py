"""Check the actual byte streams of each stage, including CPU postprocessing."""
import hashlib
import json

from model import METRICS, cases
from compare import STATUS, capture_events, check


def verify(events, addr, expected, height, inputs):
    starts, ends = events['start'], events['done']
    rounds = len(expected)
    count = 34*height + 1 if height else 1
    check(len(starts) == len(ends) == count*rounds, 'Wrong command count')
    check(all(a < b for a, b in zip(starts, ends)), 'Unordered launch/completion')
    # Byte stores replicate data on unused lanes in RTL. Only lanes selected
    # by WSTRB change memory. Keep the original byte address and lane mask.
    cpu = []
    metrics = []
    for item in events['dbus']:
        t, a, mask, value = item
        if not mask:
            continue
        if mask != 15:
            item[3] &= sum(255 << (8*k) for k in range(4) if mask & (1 << k))
        if METRICS <= a < METRICS+12 or a == STATUS:
            check(mask == 15, 'Partial status or measurement')
            metrics.append(item)
        elif cases.BASE <= a < 0x2914f000:
            check(mask == 1 << (a%4), 'Unexpected CPU write at %#x' % a)
            cpu.append((t, a, item[3] >> (8*(a%4))))
    check(metrics and metrics[-1][1:] == [STATUS, 15, 2], 'No CPU success status')
    check(len(metrics) == (3*rounds if height else 2)+1, 'Unexpected metric count')
    cpu_iter = iter(cpu)
    writes = iter(events['writes'])
    reads = iter(events['reads'])
    read = next(reads, None)
    layers, cycles, labels = [], [], []
    pos = 0

    def sau(key, source, data, src, n):
        nonlocal pos, read
        begin, finish = starts[pos], ends[pos+n-1]
        pos += n
        seen = set()
        for _ in range(len(data)//32):
            beat = next(writes, None)
            check(beat is not None, 'Missing '+key+' output')
            t, a, mask, bits = beat
            offset = a - addr[key]
            check(begin <= t <= finish and mask == 0xffffffff and
                  0 <= offset <= len(data)-32 and offset%32 == 0 and offset not in seen,
                  f'{key} invalid write at +{t} address {a:#x}')
            check(bytes.fromhex(bits)[::-1] == data[offset:offset+32],
                  f'{key} output mismatch at +{t} address {a:#x}')
            seen.add(offset)
        # Check that the next layer consumed the preceding tensor from SRAM.
        consumed = set()
        while read and read[0] <= finish:
            t, a, bits = read
            offset = a - source
            if 0 <= offset < len(src):
                check(t >= begin and bytes.fromhex(bits)[::-1] == src[offset:offset+32],
                      f'{key} input mismatch at +{t} address {a:#x}')
                consumed.add(offset)
            read = next(reads, None)
        check(consumed == set(range(0, len(src), 32)), 'Incomplete input to '+key)
        layers.append([r, key, n, begin, finish, len(data)])

    def post(key, data):
        first = None
        for i, v in enumerate(data):
            byte = next(cpu_iter, None)
            check(byte and byte[1:] == (addr[key]+i, v), f'{key} byte {i} mismatch')
            first = first if first is not None else byte[0]
        check(ends[pos-1] < first <= byte[0] < starts[pos], 'Out of sequence '+key)
        layers.append([r, key, 0, first, byte[0], len(data)])

    for r, ref in enumerate(expected):
        if height:
            offset = r*height*32
            sau('conv', addr['input']+offset, ref['conv'],
                inputs[offset:offset+height*32], height)
            post('relu', ref['relu'])
            sau('dw', addr['relu'], ref['dw'], ref['relu'], 32*height)
            sau('pw', addr['dw'], ref['pw'], ref['dw'], height)
            post('pool', ref['pool'])
            sau('fc', addr['pool'], ref['fc'], ref['pool']+bytes(992), 1)
            measure, label, errors = metrics[3*r:3*r+3]
            check(label[1:] == [METRICS+4, 15, ref['label']], 'Wrong classification')
            labels.append(label[3])
        else:
            key = 'input' if r%2 else 'other'
            source = 'other' if r%2 else 'input'
            sau(key, addr[source], ref[key], expected[r-1][source] if r else inputs[:1024], 1)
            if r+1 < rounds:
                continue
            measure, errors = metrics[:2]
        check(measure[1] == METRICS and measure[3] > 0 and
              errors[1:] == [METRICS+8, 15, 0] and ends[pos-1] < measure[0] < errors[0],
              'CPU verification or measurement failed')
        cycles.append(measure[3])
    check(next(writes, None) is None and next(cpu_iter, None) is None, 'Extra output')
    loads = [a for _, a, mask, _ in events['dbus'] if not mask and
             cases.BASE <= a < 0x2914f000]
    wanted = []
    if height:
        for r in range(rounds):
            for key, size in [('conv', 1024*height), ('pw', 1024*height), ('fc', 32)]:
                wanted.extend(range(addr[key], addr[key]+size))
            for i in range(32):
                wanted.extend([addr['fc']+i, addr['golden']+32*r+i])
    else:
        final = addr['other' if rounds%2 else 'input']
        for i in range(1024):
            wanted.extend([final+i, addr['golden']+i])
    check(loads == wanted, 'Unexpected CPU postprocessing or verification loads')
    return layers, cycles, labels


def fingerprint(value):
    return hashlib.sha256(json.dumps(value, separators=(',', ':'), sort_keys=True).encode()).hexdigest()


def observe(folder, addr, expected, height, rtl=False, trace=None):
    events, times = capture_events(folder, rtl=rtl, trace=trace)
    check(times['boot'] and times['boot']['dma'], 'Boot not observed')
    inputs = (folder/'dmem.bin').read_bytes()
    layers, cycles, labels = verify(events, addr, expected, height, inputs)
    record = dict(image=cases.digest(folder), cycles=cycles, labels=labels,
                  status=events['dbus'][-1][0], start=events['start'], done=events['done'],
                  boot=fingerprint({k: v for k, v in times.items() if k != 'entry_ps'}),
                  events={k: fingerprint(v) for k, v in events.items()})
    return record, layers, times.get('entry_ps')
