"""Separate PE mode probes from mathematical operators using standard GEMM."""
from pathlib import Path
import random
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import cases

# These probes use packed direct ABD inputs and the same MSET sequence as the GEMM
# control, changing only bits 7:6 in MSET4. The CPU compares to the requested
# operation. A reproduced mismatch is a diagnostic, never an operator PASS.
MODES = {'control': 0, 'probe_transpose': 2, 'probe_add': 3}
REUSE = {'reuse_control': 0, 'reuse_probe_transpose': 2, 'reuse_probe_add': 3}
NAMES = list(MODES) + ['transpose', 'add'] + list(REUSE)
ATBD = """using namespace matmul_n32_pipeline_detail;
    wait_all();
    setins1((uint32_t)a, (uint32_t)b);
    setins2(1U<<24, a_reg2_low(1, 1));
    setins3(a_reg3_high(1), a_reg3_low(1, 1));
    setins4(a_reg4_high(1, 0, 0) | (MODEU << 6), 0U);
    setins5(a_reg5_high(1), a_reg5_low(1, 1));
    setins6(a_reg6_high(1), a_reg6_low(1));
    start_a_command((uint32_t)out, 1, 1);
    wait_all();"""
ADD = """using namespace matmul_n32_pipeline_detail;
    wait_all();
    stage_a_command((uint32_t)a, (uint32_t)bias, 1, 1, 2, 1, 1, 0);
    start_a_command((uint32_t)out, 1, 1);
    wait_all();
    stage_a_command((uint32_t)b, (uint32_t)bias, 1, 1, 0, 1, 1, 0);
    start_a_command((uint32_t)out, 1, 1);
    wait_all();"""
DIRECT = """using namespace matmul_n32_pipeline_detail;
    wait_all();
    setins1((uint32_t)a, (uint32_t)b);
    setins2(1U<<24, 32U|(32U<<6)|(1U<<14)|(1U<<20));
    setins3(1U|(32U<<8)|(1U<<22), 1U|(1U<<8)|(1U<<22));
    setins4(CONTROL, 0U);
    setins5(1U|(32U<<8)|(32U<<14)|(1U<<22), 1U|(1U<<8)|(1U<<16)|(1U<<24));
    setins6(1U, 32U|(1U<<6)|(1U<<12)|(1U<<18)|(1U<<24));
    setins7(32U|(32U<<6)|(1U<<14)|(1U<<20)|(1U<<31), (uint32_t)out);
    wait_all();"""


def tensors(name):
    rng = random.Random(20261222)
    x, y = [[rng.randint(-128, 127) for _ in range(1024)] for _ in range(2)]
    identity = bytes(int(i == j) for i in range(32) for j in range(32))
    a, b, aux = cases.signed8(x), cases.signed8(y), b''
    if name.endswith('control'):
        result = [max(-128, min(127, sum(x[32*i+k]*y[32*k+j] for k in range(32))))
                  for i in range(32) for j in range(32)]
    elif name.endswith('add'):
        result = [max(-128, min(127, p+q)) for p, q in zip(x, y)]
    elif name.endswith('transpose'):
        result = [x[32*j+i] for i in range(32) for j in range(32)]
    else:
        raise ValueError(name)
    if name in MODES:
        a = cases.signed8(x[(31-r)*32+i] for i in range(32) for r in range(32))
        command = DIRECT.replace('CONTROL', hex((1<<20) | (MODES[name]<<6))+'U')
    elif name in REUSE:
        command = ATBD.replace('MODEU', str(REUSE[name])+'U')
    elif name == 'transpose':
        # The identity matrix is invariant under column packing. X stays
        # unmodified in the B operand. The SAU transposes the output I*X.
        a, b = identity, a
        command = DIRECT.replace('CONTROL', '(1U<<20)|(1U<<8)')
    else:
        # Reuse firmware.cc.in's third buffer for a matrix, not a bias vector.
        aux = identity
        command = ADD
    return cases.MAT, command, a, b, aux, cases.signed8(result)
