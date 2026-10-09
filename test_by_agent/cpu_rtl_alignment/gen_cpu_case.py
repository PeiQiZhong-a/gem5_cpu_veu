#!/usr/bin/env python3
"""Generate one raw RV32IM CPU timing case for gem5 and Mikui VCS."""

import argparse
import csv
from pathlib import Path


EBREAK = 0x00100073


def encode_addi(rd, rs1, imm):
    return ((imm & 0xFFF) << 20) | (rs1 << 15) | (rd << 7) | 0x13


def encode_lui(rd, imm20):
    return ((imm20 & 0xFFFFF) << 12) | (rd << 7) | 0x37


def encode_r(funct7, funct3, rd, rs1, rs2):
    return (
        (funct7 << 25) | (rs2 << 20) | (rs1 << 15) |
        (funct3 << 12) | (rd << 7) | 0x33
    )


def encode_lw(rd, rs1, imm):
    return ((imm & 0xFFF) << 20) | (rs1 << 15) | (2 << 12) | (rd << 7) | 0x03


def encode_sw(rs2, rs1, imm):
    value = imm & 0xFFF
    return (
        ((value >> 5) << 25) | (rs2 << 20) | (rs1 << 15) |
        (2 << 12) | ((value & 0x1F) << 7) | 0x23
    )


def encode_branch(funct3, rs1, rs2, imm):
    value = imm & 0x1FFF
    return (
        (((value >> 12) & 1) << 31) |
        (((value >> 5) & 0x3F) << 25) |
        (rs2 << 20) | (rs1 << 15) | (funct3 << 12) |
        (((value >> 1) & 0xF) << 8) |
        (((value >> 11) & 1) << 7) | 0x63
    )


def program():
    # The dependency chain deliberately covers ALU forwarding, RV32M MUL,
    # registered store/load, a taken branch flush, and the DIVU non-skip path.
    return [
        (encode_addi(1, 0, 7), "addi x1,x0,7"),
        (encode_addi(2, 0, 6), "addi x2,x0,6"),
        (encode_r(1, 0, 3, 1, 2), "mul x3,x1,x2"),
        (encode_lui(4, 0x20010), "lui x4,0x20010"),
        (encode_sw(3, 4, 0), "sw x3,0(x4)"),
        (encode_lw(5, 4, 0), "lw x5,0(x4)"),
        (encode_branch(0, 5, 3, 8), "beq x5,x3,+8"),
        (encode_addi(10, 0, 1), "wrong-path addi"),
        (encode_addi(7, 0, 9), "branch-target addi"),
        (encode_r(1, 5, 6, 3, 1), "divu x6,x3,x1"),
        (encode_addi(10, 0, 0), "addi x10,x0,0"),
        (EBREAK, "ebreak"),
    ]


def write_words(path, words):
    path.write_text("".join("{:08x}\n".format(word) for word in words), encoding="ascii")


def split_mod4(words, directory, prefix):
    for lane in range(4):
        write_words(directory / "{}_{}.hex".format(prefix, lane), words[lane::4])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--outdir", type=Path, required=True)
    args = parser.parse_args()
    args.outdir.mkdir(parents=True, exist_ok=True)
    rtl_dir = args.outdir / "rtl_firmware"
    rtl_dir.mkdir(parents=True, exist_ok=True)

    entries = program()
    words = [word for word, _ in entries]
    write_words(args.outdir / "instr_mem.hex", words)
    write_words(args.outdir / "data_mem.hex", [0, 0, 0, 0])
    split_mod4(words, rtl_dir, "instruction_mod4")
    split_mod4([0, 0, 0, 0], rtl_dir, "globala_mod4")
    split_mod4([0, 0, 0, 0], rtl_dir, "globalb_mod4")

    with (args.outdir / "instructions.csv").open("w", newline="", encoding="ascii") as output:
        writer = csv.writer(output)
        writer.writerow(("pc", "encoding", "assembly", "expected_retire"))
        for index, (word, assembly) in enumerate(entries):
            writer.writerow(("0x{:08x}".format(index * 4),
                             "0x{:08x}".format(word), assembly,
                             0 if assembly == "wrong-path addi" else 1))


if __name__ == "__main__":
    main()
