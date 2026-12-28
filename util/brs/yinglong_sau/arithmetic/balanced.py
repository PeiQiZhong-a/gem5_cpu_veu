"""A 32x16 times 16x32 mixed precision GEMM with bounded INT8 partials."""
import random
from pathlib import Path


def digits(values, radix, count):
    """Balanced odd-base digits, least significant plane first."""
    half = radix//2
    for _ in range(count):
        current = [(x+half)%radix-half for x in values]
        yield current
        values = [(x-d)//radix for x,d in zip(values,current)]
    if any(values):
        raise ValueError('Not enough planes to encode input')


def generate_balanced(cases):
    rng = random.Random(20261222)
    a = [rng.randint(-32768,32767) for _ in range(512)]
    b = [rng.randint(-128,127) for _ in range(512)]
    # Hit both saturation limits and small signed outputs in the same launch.
    for k in range(16):
        a[k] = -32768
        a[16+k] = 32767
        b[32*k:32*k+5] = [-128,127,0,int(k == 0),-int(k == 0)]
    expected = [cases.quantize(sum(a[i*16+k]*b[k*32+j] for k in range(16)), True)
                for i in range(32) for j in range(32)]
    if expected[:5] != [32767,-32768,0,-8192,8192]:
        raise ValueError('Extreme vector changed')
    low = list(digits(a,5,7))
    high = list(digits(b,7,3))
    planes_a = cases.signed8(u[16*i+k] if k < 16 else 0
                             for u in low for i in range(32) for k in range(32))
    planes_b = cases.signed8(v[k*32+j] if k < 16 else 0
                             for v in high for k in range(32) for j in range(32))
    partials = [sum(u[i*16+k]*v[k*32+j] for k in range(16))
                for u in low for v in high for i in range(32) for j in range(32)]
    if max(map(abs,partials)) > 96:
        raise ValueError('Partial sum outside proven bounds')
    source = Path(__file__).with_name('balanced.inc').read_text()
    return ((cases.MAT, source, planes_a, planes_b, bytes(21*1024), cases.signed16(expected)),
            b'', cases.signed8(partials))
