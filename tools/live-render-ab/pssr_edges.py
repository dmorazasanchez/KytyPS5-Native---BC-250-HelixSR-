#!/usr/bin/env python3
"""Measure raw 4K flips of the frozen-time street replay and export 1:1 crops.

Pass one run at a time. --sign is the upper left of a 380x280 ROI around
the rear of the highway sign in the first of the final four pan frames.
Requires numpy and Pillow. No exposure normalization between runs.
"""
import argparse
import json
from pathlib import Path
import sys
import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "bc250-frame-diff"))
from frame_diff import RT_X, RT_Y, read_meta


def crop(path, x0, y0, w, h):
    m = read_meta(str(path).replace('.native.raw', '.txt'))
    if (m['width'], m['height'], m['tile_mode'], m['bytes_per_pixel']) != (3840, 2160, 27, 4):
        raise ValueError(f'not a 4K tile 27 display: {path}')
    x, y = np.arange(x0, x0+w), np.arange(y0, y0+h)[:, None]
    i = (((y >> 7)*30+(x >> 7))*16384 +
         (np.asarray(RT_X)[x % 128] ^ np.asarray(RT_Y)[y % 128])//4)
    return np.memmap(path, mode='r', dtype=np.uint8).reshape(-1, 4)[i, :3]


def luma(rgb):
    r, g, b = rgb.astype(np.float32).transpose(2, 0, 1)
    return (r+2*g+b)*.25


def wire(im, lower=False):
    # Isolate the upper cable running from the billboard toward the sky.
    # Measure edge position at half local contrast to avoid a fixed day/night threshold.
    x = np.arange(370 if lower else 270, 550)  # keep lower contour above billboard
    y = (9+.675*(590-x)).astype(int)
    # Camera idle sway shifts both wires between takes. Centre the
    # search window on the observed line before looking for the crossing.
    center = int(np.median(im[y[None, :] + np.arange(-26, 27)[:, None], x].argmin(axis=0)))-26
    y += center
    if lower:
        y += 32 + int(np.median(im[y[None, :] + np.arange(32, 99)[:, None], x].argmin(axis=0)))
    profile = im[y[None, :] + np.arange(-26, 27)[:, None], x]
    dark = np.median(profile[:5], axis=0) - profile
    peak = np.max(dark, axis=0)
    if np.min(peak) < 12 or np.max(np.abs(np.argmax(dark, axis=0)-26)) > 20:
        raise ValueError("wire outside ROI or insufficient contrast")
    h = np.median(peak)*.5
    k = (dark >= h).argmax(axis=0)
    valid = k > 0
    cols = np.arange(len(x))
    a, b = dark[k-1, cols], dark[k, cols]
    edge = y+k-1+(h-a)/np.maximum(.1, b-a)
    # A perfectly straight, sloping contour has zero second difference.
    good = valid[2:] & valid[1:-1] & valid[:-2]
    result = dict(crossing_d2_px=float(np.mean(abs(np.diff(edge, n=2)[good]))),
                gaps=int(sum(~valid)), peak=float(np.median(peak)),
                contrast_cv=float(np.std(peak)/np.mean(peak)))
    if not lower:
        result.update({'lower_'+k: v for k, v in wire(im, True).items()})
    return result


def texture(im):
    # RMS difference of neighbouring pixels, and separately of 4x4 box means.
    def rms(a):
        return float(np.sqrt(.5*(np.mean(np.diff(a, axis=0)**2)+np.mean(np.diff(a, axis=1)**2))))
    h, w = im.shape
    return dict(pixel=rms(im), block4=rms(im.reshape(h//4, 4, w//4, 4).mean(axis=(1, 3))))


def register(a, b):
    # Fit a local translation per pair. Compare bilinear samples at the
    # midpoint, so neither member alone is resampled. Includes TAA history,
    # motion blur, non-rigid parallax, dither and residual registration error.
    def shift(im, dx, dy, stride):
        x, y = int(np.floor(dx)), int(np.floor(dy))
        fx, fy = dx-x, dy-y
        def block(i, j):
            return im[12+j:j-12:stride, 12+i:i-12:stride]
        return ((block(x, y)*(1-fx)+block(x+1, y)*fx)*(1-fy) +
                (block(x, y+1)*(1-fx)+block(x+1, y+1)*fx)*fy)
    def cost(dx, dy, step):
        return float(abs(shift(a, -.5*dx, -.5*dy, step)-shift(b, .5*dx, .5*dy, step)).mean())
    x, y = 0, 0
    for jump, radius, stride in [(1, 7, 4), (.25, 4, 2), (.0625, 3, 1)]:
        dx = np.arange(-radius, radius+1)*jump
        v, x, y = min((cost(x+i, y+j, stride), x+i, y+j) for i in dx for j in dx)
    return dict(dx=float(x), dy=float(y), mae=v)


def analyze(run, out, sign):
    frames = sorted((run/'trace').glob('flip_*.native.raw'), key=lambda p: int(p.name.split('_')[1].split('.')[0]))
    if len(frames) != 14:
        raise ValueError('expected a 5+5+4 capture')
    out.mkdir(parents=True, exist_ok=True)
    stats = {}
    for key, roi, seq in [('wire', (997, 10, 590, 345), frames[:5]),
                          ('print', (1000, 280, 400, 184), frames[:5]),
                          ('leaves', (1660, 120, 512, 460), frames[:5]),
                          ('sign', (*sign, 380, 280), frames[-4:])]:
        rgb = [crop(p, *roi) for p in seq]
        Image.fromarray(rgb[0]).save(out/(run.name+'-'+key+'.png'))
        ims = [luma(frame) for frame in rgb]
        pairs = [register(a, b) for a, b in zip(ims, ims[1:])] if key in ('wire', 'sign') else []
        measurements = [(wire if key == 'wire' else texture)(im) for im in ims]
        stats[key] = dict(roi=roi, frames=[p.stem for p in seq],
                          means={k: float(np.mean([m[k] for m in measurements])) for k in measurements[0]},
                          pairs=pairs, residual_mae=np.mean([p['mae'] for p in pairs]) if pairs else None)
    return stats


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--sign', type=int, nargs=2, required=True)
    args = parser.parse_args()
    print(json.dumps(analyze(args.run, args.out, args.sign), indent=2))
