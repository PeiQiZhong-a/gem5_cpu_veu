#!/usr/bin/env python3
"""Match the local Yinglong sources and optionally the exact VCS artifacts used."""
import argparse
import hashlib
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent


def validate(root, files):
    failures = []
    for name, expected in files.items():
        p = root/name
        if not p.is_file():
            failures.append('missing '+name)
        elif hashlib.sha256(p.read_bytes()).hexdigest() != expected:
            failures.append('changed '+name)
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rtl', type=Path,
                        default=HERE.parents[4]/'npu_lpnpu-yinglong-develop-test')
    parser.add_argument('--original-build', type=Path,
                        help='Verify the original binary files, not a recompiled VCS build')
    args = parser.parse_args()
    manifest = json.loads((HERE/'yinglong_sources.json').read_text())
    failed = []
    for key, folder in [('source_files', args.rtl), ('drivers', args.rtl),
                        ('artifacts', args.original_build)]:
        if folder:
            files = manifest[key]
            errors = validate(folder, files)
            print(key, len(files)-len(errors), '/', len(files))
            failed.extend(errors)
    for error in failed:
        print(error)
    return int(bool(failed))


if __name__ == '__main__':
    raise SystemExit(main())
