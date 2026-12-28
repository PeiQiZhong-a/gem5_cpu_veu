"""Generate identical CPU firmware and inputs for gem5 and the Yinglong testbench."""
import hashlib
import random
import struct
import subprocess
from pathlib import Path
from string import Template

HERE = Path(__file__).resolve().parent
BASE = 0x29120000
MAT = "matmul_n32_v2.hpp"

# M, K, N. Exercise all five dispatches in Matmul_n32_clean.
MATRICES = {
    "A32": (32, 32, 32), "A64": (32, 32, 64), "A2": (64, 32, 64),
    "breuse": (64, 32, 32), "ret": (32, 288, 32),
    "multi_n": (32, 32, 288), "many_k": (32, 544, 32),
    "gemm_sat": (32, 64, 32), "b3": (96, 64, 32),
    "a3": (32, 128, 96), "k256": (32, 256, 32),
    "tretain": (32, 64, 32),
}
# Kernel, input channels, height, width, stride. K=1 uses the PW driver.
CONVS = {
    "conv3": (3, 2, 3, 32, 1), "conv5": (5, 1, 1, 64, 2),
    "conv7": (7, 2, 1, 32, 1), "compact": (3, 29, 1, 64, 1),
    "conv3s2": (3, 2, 3, 64, 2), "conv5s1": (5, 2, 3, 32, 1),
    "conv7s2": (7, 2, 3, 64, 2), "conv_ret": (7, 20, 1, 32, 1),
    "dw3": (3, 1, 3, 32, 1), "dw5": (5, 1, 5, 32, 1),
    "dw7": (7, 1, 7, 32, 1), "dw3s2": (3, 1, 3, 64, 2),
    "dw5s2": (5, 1, 5, 64, 2), "dw7s2": (7, 1, 7, 64, 2),
    "pw": (1, 32, 1, 32, 1), "pw64": (1, 64, 1, 32, 1),
    "pw_no_bias": (1, 32, 1, 64, 1),
    "conv_pipe": (3, 3, 3, 32, 1), "conv_oc64": (3, 2, 1, 32, 1),
    "compact5": (5, 20, 1, 64, 1), "conv7_w64": (7, 1, 1, 64, 1),
    "dw_multi": (3, 3, 5, 64, 1), "dw_split": (5, 2, 3, 288, 1),
    "pw96": (1, 96, 1, 32, 1), "pw_oc64": (1, 32, 2, 32, 1),
}
DIRECT = ("ordinary", "ctrans", "abdt", "register1", "ordinary_diag")
DIAGNOSTICS = ("wide", "abtd", "wide_diag", "abtd_diag")
MODE_PROBES = {"pe2": 2, "pe3": 3}
CASES = list(DIRECT) + list(MATRICES) + list(CONVS)


# Opt-in tiled workloads. Keep the original 42-case acceptance set stable.
EXTENDED = ["gemm_k960", "conv_h8", "dw_h8", "pw_h8"]
MATRICES["gemm_k960"] = (32, 960, 32)
CONVS.update(conv_h8=(3, 2, 8, 32, 1), dw_h8=(3, 32, 8, 32, 1),
             pw_h8=(1, 96, 8, 32, 1))


def signed8(values):
    return bytes(v & 255 for v in values)


def signed16(values):
    return b"".join(struct.pack("<h", v) for v in values)


def quantize(value, wide=False, shift=2):
    limit = 32768 if wide else 128
    return max(-limit, min(limit - 1, value >> shift))


def matrix(name, shape=None, seed=None):
    diagonal = name.endswith("_diag")
    if diagonal:
        name = name[:-5]
    rng = random.Random(seed if seed is not None else (20261203 if name.startswith("A") else 20261212))
    wide = name == "wide"
    m, k, n = shape or MATRICES.get(name, (32, 16 if wide else 32, 32))
    shift = {"gemm_sat": 0, "k256": 12}.get(name, 2)
    limits = (-128, 127) if name in ("gemm_sat", "k256") else (-4, 4)
    if diagonal:
        # 4I times 4I gives 4I after shifting. In the rectangular wide case
        # the first 16 diagonal elements are 400, requiring a high byte.
        a = [(400 if wide else 4) if i == j else 0 for i in range(m) for j in range(k)]
        b = [4 if i == j else 0 for i in range(k) for j in range(n)]
    else:
        a = [rng.randint(-500, 500) if wide else rng.randint(*limits) for _ in range(m*k)]
        b = [rng.randint(*limits) for _ in range(k*n)]
    gold = [quantize(sum(a[r*k+i]*b[i*n+j] for i in range(k)), wide, shift)
            for r in range(m) for j in range(n)]
    if shape or name in MATRICES:
        cmd = f"Matmul_n32_clean(a,b,out,{m},{k},{n},{shift});"
        if name == "tretain":
            # The stock dispatch uses RETAIN. Select TRETAIN for the first
            # half and consume the retained sums with an ordinary second half.
            cmd = """using namespace matmul_n32_pipeline_detail;
    wait_all();
    stage_a_command((uint32_t)a, (uint32_t)b, 1, 1, 3, 2, 1, 2);
    start_a_command((uint32_t)out, 1, 1);
    wait_all();
    stage_a_command((uint32_t)(a+32), (uint32_t)(b+1024), 1, 1, 0, 2, 1, 2);
    start_a_command((uint32_t)out, 1, 1);
    wait_all();"""
        return MAT, cmd, signed8(a), signed8(b), b"", signed8(gold)

    # Direct ABD feeds one reversed activation column per beat. Wide MACs
    # take low/high bytes on alternating beats, repeating the same weights.
    packed = [a[(r if name == "ctrans" else 31-r)*k+i] >> bit for i in range(k)
              for bit in ((0, 8) if wide else (0,)) for r in range(32)]
    if name == "abtd":
        # ABTD candidate path loads B into the transposer first. The
        # vertical stream holds the packed activation columns.
        bt = [b[(31-j)*k+i] for j in range(n) for i in range(k)]
        ref = [quantize(sum(a[r*k+i]*b[j*k+i] for i in range(k)))
               for r in range(m) for j in range(n)]
        cmd = """while (__kuiloong_kl_mgetins7lsb() & 0x80000000u) {}
    __kuiloong_kl_msetins1((uint32_t)a,(uint32_t)b);
    __kuiloong_kl_msetins2(1U<<24,1U|(1U<<6)|(32U<<14));
    __kuiloong_kl_msetins3((1U<<8)|(1U<<14)|(32U<<22),1U|(1U<<8)|(1U<<22));
    __kuiloong_kl_msetins4(2U|(1U<<4)|(2U<<15)|(1U<<20),0U);
    __kuiloong_kl_msetins5((1U<<8)|(1U<<14)|(32U<<22),32U|(1U<<8)|(1U<<16)|(1U<<24));
    __kuiloong_kl_msetins6((1U<<8)|(1U<<16)|(1U<<24),1U|(32U<<6)|(1U<<12)|(1U<<18)|(1U<<24));
    __kuiloong_kl_msetins7(1U|(1U<<6)|(32U<<14)|(1U<<20)|(1U<<31),(uint32_t)out);
    while (__kuiloong_kl_mgetins7lsb() & 0x80000000u) {}"""
        return MAT, cmd, signed8(bt), signed8(packed), b"", signed8(ref)
    if wide:
        b = [b[i*n+j] for i in range(k) for _ in range(2) for j in range(n)]
    control = (2 << 15) | (1 << 20) | (wide << 14)
    # These probes keep the original GEMM inputs and mathematical reference.
    # They check the observed PE routing only.
    if name in MODE_PROBES:
        control |= MODE_PROBES[name] << 6
    if name == "ctrans":
        control |= 1 << 8
        gold = [gold[r*n+j] for j in range(n) for r in range(m)]
    if name == "register1":
        control |= 1 << 2
    if name == "abdt":
        control |= 3
    rows = 2 if wide else 1
    cmd = f"""while (__kuiloong_kl_mgetins7lsb() & 0x80000000u) {{}}
    __kuiloong_kl_msetins1((uint32_t)a,(uint32_t)b);
    __kuiloong_kl_msetins2(1U<<24, 32U|(32U<<6)|(1U<<14)|(1U<<20));
    __kuiloong_kl_msetins3(1U|(32U<<8)|(1U<<22),32U|(1U<<8)|(1U<<22));
    __kuiloong_kl_msetins4({control:#x}U,0U);
    __kuiloong_kl_msetins5(1U|(32U<<8)|(32U<<14)|(1U<<22),1U|(1U<<8)|(1U<<16)|(1U<<24));
    __kuiloong_kl_msetins6(1U,32U|(1U<<6)|(1U<<12)|(1U<<18)|(1U<<24));
    __kuiloong_kl_msetins7(32U|(32U<<6)|({rows}U<<14)|(1U<<20)|(1U<<31),(uint32_t)out);
    while (__kuiloong_kl_mgetins7lsb() & 0x80000000u) {{}}"""
    ref = signed16(gold) if wide else signed8(gold)
    return MAT, cmd, signed8(packed), signed8(b), b"", ref


def convolution(name, shape=None, seed=20261212):
    k, c, h, w, stride = shape or CONVS[name]
    rng = random.Random(seed)
    dw = name.startswith("dw")
    oc = c if dw else (64 if name.endswith("_oc64") else 32)
    weight_columns = 1 if dw else oc
    x = [rng.randint(-4, 4) for _ in range(c*h*w)]
    weights = [rng.randint(-4, 4) for _ in range(c*k*k*weight_columns)]
    bias = [rng.randint(-25, 25) if name != "pw_no_bias" else 0 for _ in range(oc)]
    gold = []
    for o in range(oc):
        for y in range(0, h, stride):
            for j in range(0, w, stride):
                value = bias[o]
                for channel in ([o] if dw else range(c)):
                    for ky in range(k):
                        iy = y + ky - k//2
                        if not 0 <= iy < h:
                            continue
                        for kx in range(k):
                            ix = j + kx - k//2
                            if 0 <= ix < w:
                                tap = (channel*k+ky)*k+kx
                                weight = weights[tap if dw else tap*oc+o]
                                value += x[(channel*h+iy)*w+ix] * weight
                gold.append(quantize(value))
    if dw:
        weights = [v for v in weights for _ in range(32)]
        bias = [v for v in bias for _ in range(32)]
        header = "DW2d.hpp"
        cmd = f"DepthwiseConv2d(a,b,bias,out,{c},{h},{w},{k},{stride},{k//2},2);"
    elif k == 1:
        header = "pwconv2d.hpp"
        bias_arg = "nullptr" if name == "pw_no_bias" else "bias"
        cmd = f"PointwiseConv2d(a,b,{bias_arg},out,{c},{oc},{h},{w},2);"
    else:
        header = "conv_height_only_compact_window_v2.hpp"
        cmd = (f"Conv_sa_padding_rfo_compact_window_tile(a,{c},{h},{w},b,{oc},"
               f"{k},bias,out,{stride},{k//2},2);")
    return header, cmd, signed8(x), signed8(weights), signed16(bias), signed8(gold)


def hex_image(path, raw):
    path.write_text("".join(raw[i:i+16][::-1].hex()+"\n" for i in range(0, len(raw), 16)))


def digest(folder):
    return hashlib.sha256((folder/"imem.bin").read_bytes() +
                          (folder/"dmem.bin").read_bytes()).hexdigest()


def build(name, folder, rtl, text_hex=None, tensors=None):
    folder.mkdir(parents=True, exist_ok=True)
    if tensors is None:
        tensors = convolution(name) if name in CONVS else matrix(name)
    header, cmd, a, b, bias, gold = tensors
    data = bytearray()
    addresses = {}
    for key, content in (("a", a), ("b", b), ("bias", bias), ("golden", gold),
                         ("out", b"\xa5"*len(gold)), ("metrics", b"")):
        if len(data) % 32:
            raise ValueError("Unaligned " + key)
        addresses[key] = hex(BASE + len(data)) + "u"
        data.extend(content)
    if len(data) + 8 > 65536:
        raise ValueError("Input exceeds the default first SRAM bank")
    source = Template((HERE/"firmware.cc.in").read_text()).substitute(
        header=header, command=cmd, size=len(gold), **addresses)
    (folder/"firmware.cc").write_text(source)
    write_images(folder, rtl, data, len(gold), text_hex, name == "conv_pipe")


def write_images(folder, rtl, data, output_size, text_hex=None, pipeline=False):
    bench = rtl/"software/benchmarks/yinglong_sau_test"
    scripts = bench/"scripts"
    if text_hex is None:
        flags = ["--target=riscv32-unknown-elf", "-march=rv32imc_zicsr", "-mabi=ilp32",
                 "-mno-relax", "-ffreestanding", "-nostdlib", "-Os"]
        if pipeline:
            flags.append("-DACENN_CONV_COMMAND_PIPELINE")
        subprocess.run(["clang++", *flags, "-Xclang", "-target-feature", "-Xclang", "+xkl",
                        "-I", str(bench), "-I", str(bench/"common"), "-I", str(rtl),
                        "-c", "firmware.cc", "-o", "firmware.o"], cwd=folder, check=True)
        subprocess.run(["clang", *flags, str(scripts/"start.S"), "firmware.o",
                        "-Wl,-T,"+str(scripts/"firmware.lds"), "-o", "firmware.elf"],
                       cwd=folder, check=True)
        subprocess.run(["llvm-objcopy", "-O", "binary", "-j", ".text", "firmware.elf",
                        "text.bin"], cwd=folder, check=True)
        code = (folder/"text.bin").read_bytes()
    else:
        # Offline replay uses only the original instruction bytes. Input and
        # golden tensors are regenerated and the full image hash is checked.
        code = bytes.fromhex(text_hex)
    size = (len(code)+8+15) & ~15
    if size > 65536:
        raise ValueError("IMEM overflow")
    imem = (struct.pack("<II", size, len(data)) + code).ljust(65536, b"\0")
    (folder/"imem.bin").write_bytes(imem)
    (folder/"dmem.bin").write_bytes(data)
    (folder/"output_size").write_text(str(output_size)+"\n")
    hex_image(folder/"instruction.hex", imem)
    for bank in range(3):
        raw = data if bank == 0 else b""
        hex_image(folder/f"memory_mod_{bank}.hex", raw.ljust(65536, b"\0"))
