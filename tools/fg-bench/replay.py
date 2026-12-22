#!/usr/bin/env python3
"""Real game frames for fg_bench, scored against the true picture in the middle.

A capture (KYTY_FRAMEGEN_NATIVE_CAPTURE of the 2026-12-15 builds: fg-dump.jsonl + fg-00N.bin) of three frames in a row
gives a test with a known answer: build the picture between the first and the third, compare it with the second. The
motion is twice what a player sees, so it is the hard version.

  replay.py prepare CAPTURE_DIR FILE             input for fg_bench 18 0 replay=FILE dump=OUT out=2160 fg=1440
  replay.py score CAPTURE_DIR OUT [x,y,w,h ...]  mean error, whole picture and per box (boxes in a 1280x720 picture)
"""
import json, sys
import numpy as np

GW, GH = 1920, 1080

def load(d, i):
    e = [json.loads(l) for l in open(f"{d}/fg-dump.jsonl")][i]
    raw = np.fromfile(f"{d}/fg-{i:03d}.bin", np.uint8)
    part = lambda k: raw[e["off"][k]:e["off"][k] + e["bytes"][k]]
    assert (e["gw"], e["gh"], e["pitch"], e["mv_scale"]) == (GW, GH, GW, [1, 1]), "another guide layout"
    return e, dict(real=part(0), depth=part(2), motion=part(3).view(np.float16).reshape(GH, GW, 2), scene=part(4))

def prepare(d, out):
    (e0, a), (_, m), (e2, b) = (load(d, i) for i in range(3))
    # motion from the third frame to the first: its own, then the second frame's where that lands
    y, x = np.mgrid[0:GH, 0:GW]
    v = b["motion"].astype(np.float32)
    ix = np.clip(np.rint(x + v[..., 0]), 0, GW - 1).astype(int)
    iy = np.clip(np.rint(y + v[..., 1]), 0, GH - 1).astype(int)
    whole = (v + m["motion"].astype(np.float32)[iy, ix]).astype(np.float16)
    with open(out, "wb") as f:
        np.array(e0["jitter"] + e2["jitter"], np.float32).tofile(f)
        for s, motion in ((a, a["motion"]), (b, whole)):
            for part in (s["depth"], motion, s["scene"], s["real"]): part.tofile(f)

def score(d, out, boxes):
    e, m = load(d, 1)
    w, h = e["hudless_w"], e["hudless_h"]
    truth = m["scene"].reshape(h, w, 4)[..., :3].astype(np.int16)
    got = np.fromfile(out, np.uint8).reshape(h, w, 4)[..., :3].astype(np.int16)
    err = np.abs(got - truth).mean(-1)
    row = [f"all {err.mean():.3f}"]
    for b in boxes:
        x, y, bw, bh = (int(float(v) * w / 1280) for v in b.split(","))
        row.append(f"[{b}] {err[y:y + bh, x:x + bw].mean():.3f}")
    print("  ".join(row))

if __name__ == "__main__":
    if len(sys.argv) >= 4 and sys.argv[1] == "prepare": prepare(sys.argv[2], sys.argv[3])
    elif len(sys.argv) >= 4 and sys.argv[1] == "score": score(sys.argv[2], sys.argv[3], sys.argv[4:])
    else: sys.exit(__doc__)
