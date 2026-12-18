#!/usr/bin/env python3
"""Check historical raw mfsr2 crop sequences against the exact per-source wire offsets."""
import argparse
import json
from pathlib import Path

import numpy as np


def planes(root, i, exposure):
    def read(index, dtype, channels):
        return np.fromfile(root / 'planes' / f'{i}-{index}.raw', dtype).reshape(512, 1024, channels).astype('f')
    rgb = read(0, '<f2', 4)[:, :, :3]
    l = (rgb @ np.array([.2126, .7152, .0722], 'f')) * exposure
    return l / (1 + l), read(1, '<f4', 1)[:, :, 0], read(2, '<f2', 2)


def bilinear(im, x, y):
    i, j = np.floor(x).astype('i'), np.floor(y).astype('i')
    a, b = x - i, y - j
    return (1-b) * ((1-a)*im[j, i] + a*im[j, i+1]) + b*((1-a)*im[j+1, i] + a*im[j+1, i+1])


def audit(root, start):
    rows = [json.loads(l) for l in (root / 'upscaler-events.jsonl').open() if '"event":"temporal_done"' in l or '"event":"pssr_samples"' in l]
    js = {e['id']: np.array(e['jitter']) for e in rows if e['event'] == 'temporal_done' and e['ok']}
    ex = {e['id']: e['exposure'][0] for e in rows if e['event'] == 'pssr_samples'}
    prev, _, _ = planes(root, start, ex[start])
    sums, registration, n = {}, {}, 0
    for i in range(start+1, start+12):
        y, depth, motion = planes(root, i, ex[i])
        grad = np.hypot(*np.gradient(y))
        dg = np.hypot(*np.gradient(np.log(depth.clip(1e-6))))
        for k in range(-2, 3):
            registration[k] = registration.get(k, 0) + float(np.mean(grad*np.roll(dg, k, 1))) / 11
        j, x = np.where((grad > .04) & (np.abs(motion).max(2) < 6))
        valid = (j > 14) & (x > 14) & (j < 497) & (x < 1009)
        j, x = j[valid], x[valid]
        n += x.size
        m = motion[j, x]
        dj = js[i-1] - js[i]
        for label, offset in {
            'as_sent': m+dj, 'zero': dj, 'reverse': -m+dj, 'flip_y': m*[1,-1]+dj,
            'half': m*.5+dj, 'double': m*2+dj, 'no_jitter': m, 'opposite': m-dj,
            'lag': m+js[i-2]-js[i-1], 'lead': m+js[i]-js[i+1],
        }.items():
            pred = bilinear(prev, x+offset[..., 0], j+offset[..., 1])
            sums[label] = sums.get(label, 0) + np.abs(y[j, x]-pred).sum()
        prev = y
    return dict(first=start, pixels=n, mae={k:round(float(v/n), 6) for k,v in sums.items()}, depth_edge_dx=registration)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path)
    args = parser.parse_args()
    print(json.dumps([audit(args.run, i) for i in (520, 800)], indent=2))
