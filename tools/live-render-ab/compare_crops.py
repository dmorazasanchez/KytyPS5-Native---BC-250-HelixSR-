#!/usr/bin/env python3
"""Compare matching screenshots (or short screenshot sequences) of two A/B arms on the same crops.

Haze and softness proxies per crop, computed on Rec.709 luma of the 8-bit display image:
- p01 / p50 / p99 luma and the dark-channel mean (min of R,G,B over a 15x15 window: rises with veiling haze);
- RMS contrast (luma std) and local contrast (mean 9x9 window std);
- sharpness: mean Sobel gradient magnitude and Laplacian variance;
- with sequences: temporal std (per-pixel std over the frames, mean) and mean absolute frame-to-frame change
  (instability / shimmer). Use the same camera, scene and timing in both arms (a paused or static view is best).
Between the arms: MAE and PSNR of the crops (only meaningful when the views match).

Higher dark-channel / p01 with lower contrast and gradient = more haze-like in that arm. These are proxies, not a
verdict: post effects (bloom, fog, eye adaptation) move them too, so compare at a settled exposure (wait several
seconds after a change) and repeat both orders.

usage:
  compare_crops.py --a A.png --b B.png [--crop x,y,w,h ...] [--json out.json]
  compare_crops.py --seq-a DIR_A --seq-b DIR_B [--crop ...]          (PNG files sorted by name)
Crops default to four 512x512 tiles of a 3840x2160 frame (centre, sky band, ground band, a HUD-free corner).
"""
import glob
import json
import math
import os
import sys

import numpy as np
from PIL import Image

DEFAULT_CROPS = [(1664, 824, 512, 512), (1664, 120, 512, 512), (1664, 1500, 512, 512), (3200, 300, 512, 512)]


def load(path):
    img = Image.open(path).convert('RGB')
    return np.asarray(img, dtype=np.float32) / 255.0


def luma(rgb):
    return rgb[..., 0] * 0.2126 + rgb[..., 1] * 0.7152 + rgb[..., 2] * 0.0722


def box_filter(a, r):
    # mean over a (2r+1)^2 window via an integral image (edges clamped by padding)
    p = np.pad(a, r, mode='edge')
    c = p.cumsum(0).cumsum(1)
    c = np.pad(c, ((1, 0), (1, 0)))
    k = 2 * r + 1
    s = c[k:, k:] - c[:-k, k:] - c[k:, :-k] + c[:-k, :-k]
    return s / (k * k)


def min_filter(a, r):
    p = np.pad(a, r, mode='edge')
    out = np.full(a.shape, np.inf, dtype=a.dtype)
    for dy in range(2 * r + 1):
        for dx in range(2 * r + 1):
            out = np.minimum(out, p[dy:dy + a.shape[0], dx:dx + a.shape[1]])
    return out


def metrics(rgb):
    y = luma(rgb)
    gx = np.zeros_like(y)
    gy = np.zeros_like(y)
    gx[1:-1, 1:-1] = (y[:-2, 2:] + 2 * y[1:-1, 2:] + y[2:, 2:]) - (y[:-2, :-2] + 2 * y[1:-1, :-2] + y[2:, :-2])
    gy[1:-1, 1:-1] = (y[2:, :-2] + 2 * y[2:, 1:-1] + y[2:, 2:]) - (y[:-2, :-2] + 2 * y[:-2, 1:-1] + y[:-2, 2:])
    lap = np.zeros_like(y)
    lap[1:-1, 1:-1] = y[:-2, 1:-1] + y[2:, 1:-1] + y[1:-1, :-2] + y[1:-1, 2:] - 4 * y[1:-1, 1:-1]
    mean = box_filter(y, 4)
    var = np.maximum(box_filter(y * y, 4) - mean * mean, 0)
    dark = min_filter(rgb.min(axis=2), 7)
    return {
        'p01': float(np.percentile(y, 1)), 'p50': float(np.percentile(y, 50)), 'p99': float(np.percentile(y, 99)),
        'dark_channel': float(dark.mean()), 'rms_contrast': float(y.std()), 'local_contrast': float(np.sqrt(var).mean()),
        'gradient': float(np.hypot(gx, gy)[1:-1, 1:-1].mean()), 'laplacian_var': float(lap[1:-1, 1:-1].var()),
    }


def crop(rgb, c):
    x, y, w, h = c
    return rgb[y:y + h, x:x + w]


def pair(a, b):
    d = a - b
    mse = float((d * d).mean())
    return {'mae': float(np.abs(d).mean()), 'psnr': 99.0 if mse == 0 else 10 * math.log10(1.0 / mse)}


def temporal(frames):
    y = np.stack([luma(f) for f in frames])
    return {'temporal_std': float(y.std(axis=0).mean()),
            'frame_change': float(np.abs(np.diff(y, axis=0)).mean()) if len(frames) > 1 else 0.0}


def parse_crop(s):
    v = [int(t) for t in s.split(',')]
    if len(v) != 4:
        raise SystemExit(f'--crop needs x,y,w,h: {s}')
    return tuple(v)


def main(argv):
    args = {'crop': []}
    i = 0
    while i < len(argv):
        k = argv[i]
        if k in ('--a', '--b', '--seq-a', '--seq-b', '--json'):
            args[k[2:]] = argv[i + 1]
            i += 2
        elif k == '--crop':
            args['crop'].append(parse_crop(argv[i + 1]))
            i += 2
        else:
            raise SystemExit(__doc__)
    if 'seq-a' in args:
        fa = [load(p) for p in sorted(glob.glob(os.path.join(args['seq-a'], '*.png')))]
        fb = [load(p) for p in sorted(glob.glob(os.path.join(args['seq-b'], '*.png')))]
    elif 'a' in args:
        fa, fb = [load(args['a'])], [load(args['b'])]
    else:
        raise SystemExit(__doc__)
    if not fa or not fb or fa[0].shape != fb[0].shape:
        raise SystemExit('both arms need frames of the same size')
    crops = args['crop'] or [c for c in DEFAULT_CROPS if c[0] + c[2] <= fa[0].shape[1] and c[1] + c[3] <= fa[0].shape[0]]
    if not crops:
        h, w = fa[0].shape[:2]
        crops = [(0, 0, w, h)]
    rows = []
    for c in crops:
        ca, cb = [crop(f, c) for f in fa], [crop(f, c) for f in fb]
        ma, mb = metrics(ca[0]), metrics(cb[0])
        row = {'crop': list(c), 'a': ma, 'b': mb, 'between': pair(ca[0], cb[0])}
        if len(ca) > 1 or len(cb) > 1:
            row['a'].update(temporal(ca))
            row['b'].update(temporal(cb))
        rows.append(row)
    keys = list(rows[0]['a'].keys())
    print('| crop | metric | A | B | B-A |')
    print('|---|---|---|---|---|')
    for r in rows:
        for k in keys:
            print(f"| {','.join(map(str, r['crop']))} | {k} | {r['a'][k]:.5f} | {r['b'][k]:.5f} | {r['b'][k] - r['a'][k]:+.5f} |")
        print(f"| {','.join(map(str, r['crop']))} | MAE / PSNR | {r['between']['mae']:.5f} | {r['between']['psnr']:.2f} dB | |")
    if 'json' in args:
        with open(args['json'], 'w') as f:
            json.dump(rows, f, indent=1)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
