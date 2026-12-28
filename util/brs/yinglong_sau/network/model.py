"""Deterministic, integer-only reference independent of the SAU command stream."""
import json
import random
import sys
from collections import OrderedDict
from pathlib import Path
from string import Template

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import cases
import run
from compare import check

METRICS = cases.BASE + 0xff00


def spatial(x, height, weights, bias, depthwise=False):
    result = []
    for c in range(32):
        base = c * height * 32 if depthwise else 0
        for y in range(height):
            for col in range(32):
                acc = bias[c]
                for tap in range(9):
                    i, j = y + tap//3 - 1, col + tap%3 - 1
                    if 0 <= i < height and 0 <= j < 32:
                        w = weights[c*9+tap if depthwise else tap*32+c]
                        acc += x[base+i*32+j] * w
                result.append(cases.quantize(acc))
    return result


def network(seed, height, rounds, pattern):
    rng = random.Random(seed)

    def values(n, limit=4):
        return [rng.randint(-limit, limit) for _ in range(n)]

    plane = height*32
    if pattern == 'trained':
        model = json.loads((HERE/'trained.json').read_text())
        x = model['samples']
        check(len(x) == rounds * plane, 'Unexpected trained input shape')
        w1, w2, w3, w4 = [model['w'+str(i)] for i in range(1,5)]
        b1 = b2 = b3 = [0]*32
    else:
        x = values(rounds*plane)
        if pattern != 'random':
            tile = {'zero': [0], 'max': [127], 'min': [-128], 'alternating': [-128, 127]}[pattern]
            x = tile * (len(x)//len(tile))
        w1, w2, w3, w4 = [values(n) for n in (288, 288, 1024, 1024)]
        b1, b2, b3 = [values(32, 25) for _ in range(3)]
    # Depthwise driver broadcasts each coefficient to 32 physical lanes.
    data = OrderedDict(input=cases.signed8(x), w1=cases.signed8(w1), b1=cases.signed16(b1),
                       w2=cases.signed8(v for v in w2 for _ in range(32)),
                       b2=cases.signed16(v for v in b2 for _ in range(32)),
                       w3=cases.signed8(w3), b3=cases.signed16(b3),
                       w4=cases.signed8(w4), pool=bytes(1024))
    # Use separate 64 KiB banks for neighboring activations.
    addr = dict(conv=0x29130000, relu=0x29140000, dw=0x29131000,
                pw=0x29141000, fc=0x29132000)
    expected = []
    for r in range(rounds):
        conv = spatial(x[r*plane:(r+1)*plane], height, w1, b1)
        relu = [max(0, v) for v in conv]
        dw = spatial(relu, height, w2, b2, True)
        pw = [cases.quantize(b3[o] + sum(dw[c*plane+i]*w3[c*32+o] for c in range(32)), shift=4)
              for o in range(32) for i in range(plane)]
        pool = [sum(max(v, 0) for v in pw[c*plane:(c+1)*plane])//plane for c in range(32)]
        scores = [cases.quantize(sum(pool[c]*w4[c*32+o] for c in range(32)), shift=3)
                  for o in range(32)]
        if pattern == 'trained':
            check(scores == model['scores'][r] and
                  scores.index(max(scores)) == model['labels'][r],
                  'Integer reference differs from trained classifier')
        expected.append(dict(conv=cases.signed8(conv), relu=cases.signed8(relu),
                             dw=cases.signed8(dw), pw=cases.signed8(pw),
                             pool=cases.signed8(pool), fc=cases.signed8(scores)+bytes(992),
                             label=scores.index(max(scores))))
    data['golden'] = b''.join(item['fc'][:32] for item in expected)
    return data, addr, expected


def stress(seed, rounds):
    rng = random.Random(seed)
    x = cases.signed8(rng.randint(-128, 127) for _ in range(1024))
    # A permutation has no quantization loss over a long chain of GEMMs.
    perm = list(range(32))
    rng.shuffle(perm)
    weight = bytes(int(k == perm[j]) for k in range(32) for j in range(32))
    data = OrderedDict(input=x, weight=weight)
    expected = []
    for r in range(rounds):
        x = bytes(x[i+p] for i in range(0, 1024, 32) for p in perm)
        expected.append({'input' if r%2 else 'other': x})
    data['golden'] = x
    return data, dict(other=0x2913fc00), expected


def build(folder, rtl, seed, height, rounds, pattern, text_hex=None):
    check(1 <= rounds <= 1000 and height in (0, 1, 2, 3), 'Invalid dimensions')
    if height:
        data, addr, expected = network(seed, height, rounds, pattern)
    else:
        check(pattern == 'random', 'Stress mode uses random input')
        data, addr, expected = stress(seed, rounds)
    raw = bytearray()
    for key, value in data.items():
        check(len(value) % 32 == 0, 'Unaligned tensor')
        addr[key] = cases.BASE + len(raw)
        raw.extend(value)
    check(cases.BASE + len(raw) <= METRICS, 'Input image too large')
    addr['metrics'] = METRICS
    folder.mkdir(parents=True, exist_ok=True)
    template = HERE/('net.cc.in' if height else 'stress.cc.in')
    source = Template(template.read_text()).substitute(
        rounds=rounds, height=height, **{k: hex(v)+'u' for k, v in addr.items()})
    (folder/'firmware.cc').write_text(source)
    cases.write_images(folder, rtl, raw, len(data['golden']), text_hex)
    check(int.from_bytes((folder/'imem.bin').read_bytes()[:4], 'little') <= 4096,
          'ROM code size exceeds 4 KiB')
    return addr, expected
