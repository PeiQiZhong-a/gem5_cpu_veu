#!/usr/bin/env python3
"""Cross-check the 2026-12-22 handover index against the packaged RTL records."""
import csv
import gzip
import hashlib
import json
import re
import sys
from collections import Counter, defaultdict
from pathlib import Path

HERE = Path(__file__).resolve().parent
NET = HERE / 'network'
PERIOD_PS = 1666
FIELDS = 'group case status sau_commands veu_commands mcycle live_rtl image_sha256'.split()
SIZES = dict(legacy=48, tiled=4, network=4, shapes=32, sweep=20,
             arithmetic=5, transform=8, mixed=1)
TILED = {'gemm_k960', 'conv_h8', 'dw_h8', 'pw_h8'}
NETWORK = {'cnn', 'repeat', 'gemm1000', 'trained'}
MIXED = 'gemm_vadd_gemm'


def require(ok, message):
    if not ok:
        raise ValueError(message)


def match(row, context, **expected):
    for field, value in expected.items():
        actual = row.get(field)
        require(actual == str(value),
                f'{context} {field}: expected {value!r}, got {actual!r}')


def rows(path):
    with path.open(newline='', encoding='utf-8') as stream:
        reader = csv.DictReader(stream, strict=True)
        if path == HERE / 'acceptance.csv':
            require(reader.fieldnames == FIELDS, 'Unexpected acceptance.csv columns')
        for row in reader:
            require(None not in row and None not in row.values(),
                    f'{path.name}:{reader.line_num}: malformed row')
            yield row


def read_json(path):
    opener = gzip.open if path.suffix == '.gz' else open
    with opener(str(path), 'rt', encoding='utf-8') as stream:
        return json.load(stream)


def references():
    # Resolve trusted local filenames independently of the acceptance CSV.
    for folder, group in [(HERE, 'legacy'), (HERE / 'transform', 'transform')]:
        for path in (folder / 'reference').glob('*.json.gz'):
            case = path.name[:-len('.json.gz')]
            kind = 'tiled' if group == 'legacy' and case in TILED else group
            yield kind, case, read_json(path)
    for path in (NET / 'reference').glob('*.json'):
        if path.stem == 'shapes':
            for case, record in read_json(path).items():
                yield 'shapes', case, record
        else:
            yield 'network' if path.stem in NETWORK else 'sweep', path.stem, read_json(path)
    for path in (HERE / 'arithmetic/reference').glob('*.json'):
        yield 'arithmetic', path.stem, read_json(path)
    yield 'mixed', MIXED, read_json(HERE / 'mixed/reference.json')


def tables():
    summaries, commands = {}, defaultdict(list)
    for group, table in [('legacy', HERE / 'summary.csv'), ('tiled', NET / 'tiled.csv'),
                         ('network', NET / 'summary.csv'), ('shapes', NET / 'shapes.csv'),
                         ('sweep', NET / 'sweep.csv'), ('arithmetic', HERE / 'arithmetic/summary.csv'),
                         ('transform', HERE / 'transform/summary.csv')]:
        for row in rows(table):
            key = group, row['case']
            require(key not in summaries, f'Duplicate summary {key}')
            summaries[key] = row
        if group == 'network':
            for case in NETWORK:
                commands[group, case] = list(rows(NET / (case + '_commands.csv')))
        else:
            filename = 'commands.csv' if table.stem == 'summary' else group + '_commands.csv'
            for row in rows(table.with_name(filename)):
                commands[group, row['case']].append(row)
    commands['mixed', MIXED] = list(rows(HERE / 'mixed/commands.csv'))
    return summaries, commands


def classify(group, case):
    # Diagnostics have different meanings even when their RTL errors are zero.
    if group == 'legacy':
        if case in ('wide', 'abtd', 'wide_diag', 'abtd_diag'):
            return 'RTL_GOLDEN_DIFF'
        if case in ('pe2', 'pe3'):
            return 'RTL_GEMM_PATH'
    if group == 'transform' and 'probe_' in case:
        return 'GEMM_INSTEAD'
    return 'PASS'


def check_case(group, case, fixture, summary, commands, index):
    tag = f'{group}/{case}'
    status = classify(group, case)
    # The capture cohort is release metadata. Dates are not in the event hashes.
    earlier = (group == 'tiled' or (group == 'legacy' and status == 'PASS') or
               (group == 'network' and case != 'trained'))
    entry = fixture['entry_ps']
    rec = fixture.get('record', fixture.get('reference', fixture))
    image = rec.get('sha256', rec.get('image'))
    require(re.fullmatch('[0-9a-f]{64}', image), f'{tag} invalid image SHA256')
    cycles = rec.get('mcycle', rec.get('cycles'))
    mcycle = '/'.join(map(str, cycles)) if isinstance(cycles, list) else str(cycles)
    events = rec.get('events') if 'sha256' in rec else rec
    veu = 0
    if group == 'mixed':
        starts, ends = rec['starts'], rec['ends']
        ops = [row['operator'] for row in commands]
        require(ops == ['GEMM'] + ['VADD'] * 4 + ['GEMM'], f'{tag} operator order')
        veu = ops.count('VADD')
        for op, unit in [('GEMM', 'sau'), ('VADD', 'veu')]:
            for edge, values in [('start', starts), ('done', ends)]:
                times = [t for name, t in zip(ops, values) if name == op]
                data = json.dumps(times, separators=(',', ':')).encode()
                require(hashlib.sha256(data).hexdigest() == rec[unit + '_' + edge],
                        f'{tag} {unit} {edge} digest')
    else:
        starts, ends = events['start'], events['done']
        expected = dict(commands=len(starts))
        expected['sha256' if group in ('legacy', 'tiled') else 'image_sha256'] = image
        if group in ('legacy', 'tiled', 'transform'):
            mismatch = status in ('RTL_GOLDEN_DIFF', 'GEMM_INSTEAD')
            require((rec['errors'] > 0) == mismatch, f'{tag} inconsistent RTL errors')
            expected.update(status=status, bytes=rec['output_bytes'])
            expected['operator_mismatch_bytes' if group == 'transform' else 'rtl_errors'] = rec['errors']
        if group in ('network', 'shapes', 'sweep'):
            expected.update(mcycle=mcycle, platform='RTL+gem5')
            if group != 'shapes':
                expected.update(labels='/'.join(map(str, rec['labels'])), to_status=rec['status'])
        else:
            expected.update(rtl_mcycle=mcycle, baseline_mcycle=mcycle, timing_mcycle=mcycle)
        match(summary, tag + ' summary', **expected)

    require(len(commands) == len(starts) == len(ends) > 0, f'{tag} command count mismatch')
    match(index, tag + ' acceptance.csv', status=status, sau_commands=len(starts) - veu,
          veu_commands=veu, mcycle=mcycle, image_sha256=image,
          live_rtl='earlier' if earlier else '2026-12-22')
    first = int(group in ('legacy', 'tiled', 'transform'))
    for i, (row, start, done) in enumerate(zip(commands, starts, ends), first):
        context = f'{tag} command {i}'
        require(0 <= start < done, f'{context} invalid RTL interval')
        fields = dict(rtl_start_ps=entry + start * PERIOD_PS, rtl_done_ps=entry + done * PERIOD_PS)
        if group != 'mixed':
            fields['index'] = i
        if group in ('legacy', 'tiled'):
            fields.update(rtl_start=start, rtl_done=done, gem5_start=start, gem5_done=done)
        else:
            fields.update(start=start, done=done)
        duration = 'duration' if group in ('legacy', 'tiled', 'transform', 'mixed') else 'cycles'
        fields[duration] = done - start
        match(row, context, **fields)


def main():
    index = {}
    for row in rows(HERE / 'acceptance.csv'):
        key = row['group'], row['case']
        require(key not in index, f'Duplicate acceptance.csv case {key}')
        index[key] = row
    summaries, commands = tables()
    require(set(index) == set(commands) == set(summaries) | {('mixed', MIXED)},
            'Case sets differ between acceptance.csv, summaries and commands')
    seen = set()
    for group, case, fixture in references():
        key = group, case
        require(key in index and key not in seen, f'Unexpected or duplicate RTL reference {key}')
        seen.add(key)
        check_case(group, case, fixture, summaries.get(key), commands[key], index[key])
    require(seen == set(index), f'Missing RTL references {sorted(set(index) - seen)}')
    require(Counter(g for g, c in index) == SIZES, 'Unexpected release group counts')
    require(len({r['image_sha256'] for r in index.values()}) == len(index), 'Repeated image SHA256')
    counts = Counter(r['status'] for r in index.values())
    require(counts == dict(PASS=112, RTL_GOLDEN_DIFF=4, RTL_GEMM_PATH=2, GEMM_INSTEAD=4),
            f'Unexpected status totals {counts}')
    sau = sum(int(r['sau_commands']) for r in index.values())
    veu = sum(int(r['veu_commands']) for r in index.values())
    require((sau, veu) == (4145, 4), f'Unexpected command totals SAU={sau} VEU={veu}')
    print(f"PASS acceptance.csv: {len(index)} cases, {counts['PASS']} functional, "
          f"{len(index) - counts['PASS']} diagnostic, {sau} SAU and {veu} VEU commands")


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, TypeError, KeyError, csv.Error, EOFError) as error:
        sys.exit(f'FAIL acceptance.csv: {error}')
