#!/usr/bin/env python3
"""Report medians for identical frame numbers at a shared recorded clock."""
import argparse
import csv
from statistics import median, quantiles

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('csv', nargs='+')
parser.add_argument('--mhz', type=int, default=2230)
parser.add_argument('--warmup', type=int, default=100)
args = parser.parse_args()
for path in args.csv:
    with open(path) as src:
        pairs = {}
        for row in csv.DictReader(src):
            if int(row['frame']) < args.warmup or int(row['mhz']) != args.mhz:
                continue
            pairs.setdefault(row['frame'], {})[int(row['native'])] = row
    matched = [p for p in pairs.values() if len(p) == 2]
    if len(matched) < 130:
        raise SystemExit(f'{path}: insufficient matched samples')
    print(path, args.mhz, 'MHz', len(matched), 'pairs')
    for backend in [0, 1]:
        fields = {}
        for col in ['gpu', 'fi', 'record', 'wall']:
            data = [float(p[backend][col]) for p in matched]
            fields[col] = round(median(data), 4)
            if col == 'gpu':
                fields['gpu_p95'] = round(quantiles(data, n=20)[18], 4)
        print('native' if backend else 'SDK', fields)
