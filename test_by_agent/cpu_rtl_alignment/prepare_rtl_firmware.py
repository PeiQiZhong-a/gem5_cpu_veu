#!/usr/bin/env python3
"""Convert gem5 readmemh32 instruction/data images for Mikui bankgroup_bfm."""

import argparse
from pathlib import Path


def read_words(path):
    return [line.strip() for line in path.read_text(encoding="ascii").splitlines()
            if line.strip()]


def split(words, outdir, prefix):
    for lane in range(4):
        selected = words[lane::4] or ["00000000"]
        (outdir / "{}_{}.hex".format(prefix, lane)).write_text(
            "\n".join(selected) + "\n", encoding="ascii")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--instr", type=Path, required=True)
    parser.add_argument("--data", type=Path, required=True)
    parser.add_argument("--outdir", type=Path, required=True)
    args = parser.parse_args()
    args.outdir.mkdir(parents=True, exist_ok=True)
    split(read_words(args.instr), args.outdir, "instruction_mod4")
    split(read_words(args.data), args.outdir, "globala_mod4")
    split(["00000000"] * 4, args.outdir, "globalb_mod4")


if __name__ == "__main__":
    main()
