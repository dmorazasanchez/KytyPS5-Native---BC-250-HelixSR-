#!/usr/bin/env python3
"""Check HLX replies and compare reprojection hypotheses on native diagnostic crops.

Only compare consecutive successful frames of the same scene. Captures contain
the unfiltered scene, the packed depth/motion and optionally the packed R8.
This tests pixel conventions, not internal network feature weights.
"""
import argparse
from collections import Counter
import json
import math
from pathlib import Path
import statistics
import struct


def load_replies(path):
    replies = {}
    for line in path.read_text().splitlines():
        if '"temporal_done"' not in line:
            continue
        row = json.loads(line)
        if row["event"] == "temporal_done":
            if row["id"] in replies:
                raise ValueError("duplicate completion")
            replies[row["id"]] = row
    return replies


def percentile(values, p):
    return sorted(values)[math.ceil(len(values) * p) - 1]


def summary(rows):
    if not rows:
        raise ValueError("no temporal_done events")
    keys = ("ok", "early_guides", "mask", "filtered", "predicted", "reused", "reset", "early_release")
    jitter = [tuple(row["jitter"]) for row in rows]
    periods = [p for p in range(1, min(len(rows) // 2, 64) + 1) if jitter[p:] == jitter[:-p]]
    result = dict(count=len(rows), first=rows[0]["id"], last=rows[-1]["id"],
                  distinct=len(set(jitter)), period=min(periods, default=None),
                  gaps=sum(a["source"] + 1 != b["source"] for a, b in zip(rows, rows[1:])))
    result.update({k: sum(row[k] for row in rows) for k in keys})
    if any("live_cam" in row for row in rows):
        result["live_cam"] = sum(row.get("live_cam", 0) for row in rows)
    cams = [row["camera"] for row in rows if "camera" in row and len(row["camera"]) == 3]
    if cams:
        result["camera"] = {
            "near": [min(c[0] for c in cams), max(c[0] for c in cams)],
            "far": [min(c[1] for c in cams), max(c[1] for c in cams)],
            "fov_y": [round(min(c[2] for c in cams), 5), round(max(c[2] for c in cams), 5)],
        }
    for key in ("render", "output", "backend", "flags", "mv", "pre"):
        result[key] = sorted(set(str(row[key]) for row in rows))
    # The helper repeats its last GPU time between timestamp samples.
    # Previous builds did not report whether a sample was fresh.
    ok = [r for r in rows if r["ok"]]
    sampled = [r for r in ok if r.get("gpu_sample")]
    result["timestamp_samples"] = len(sampled)
    for key in ("ms", "rt_ms", "gpu_ms", "gpu_total_ms"):
        v = [r[key] for r in (sampled if key.startswith("gpu") else ok) if key in r]
        if v:
            result[key] = dict(mean=round(statistics.mean(v), 4), p99=percentile(v, .99))
    return result


WIDTH, HEIGHT = 1024, 512


def sample(data, x, y):
    i, j = int(x), int(y)
    dx, dy = x - i, y - j
    a = j * WIDTH + i
    b = a + WIDTH
    return ((1 - dx) * data[a] + dx * data[a + 1]) * (1 - dy) + ((1 - dx) * data[b] + dx * data[b + 1]) * dy


def errors(prev, cur, mv, dx, dy):
    # All hypotheses get the same pixels. Restrict to textured patches
    # to avoid diluting motion error with constant sky/black bars.
    totals = Counter()
    for y in range(16, HEIGHT - 16, 5):
        for x in range(16, WIDTH - 16, 5):
            i = y * WIDTH + x
            if abs(cur[i - 1] - cur[i + 1]) + abs(cur[i - WIDTH] - cur[i + WIDTH]) < .04:
                continue
            u, v = struct.unpack_from("<ee", mv, i * 4)
            if not (abs(u) < 14 and abs(v) < 14):
                continue
            totals["points"] += 1
            for name, sx, sy, jx, jy in (
                ("as_sent", 1, 1, 1, 1), ("zero_motion", 0, 0, 1, 1),
                ("reverse_motion", -1, -1, 1, 1), ("flip_mv_y", 1, -1, 1, 1),
                ("half_motion", .5, .5, 1, 1), ("double_motion", 2, 2, 1, 1),
                ("no_jitter", 1, 1, 0, 0), ("flip_jitter", 1, 1, -1, -1),
                ("flip_jitter_y", 1, 1, 1, -1),
            ):
                value = sample(prev, x + u * sx + dx * jx, y + v * sy + dy * jy)
                totals[name] += abs(cur[i] - value)
    return totals


def burst(folder, replies, start):
    last = None
    mask = Counter()
    changed = points = 0
    totals = Counter()
    for k in range(start, start + 12):
        row = replies[k]
        if not row["ok"] or not row["early_guides"] or row["mv"] != [1, 1]:
            raise ValueError(f"{k} missing matched completion or unit vectors")

        def read(index, bpp):
            data = (folder / f"{k}-{index}.raw").read_bytes()
            if len(data) != WIDTH * HEIGHT * bpp:
                raise ValueError("short plane")
            return data

        cur = [.2126*r + .7152*g + .0722*b for r, g, b, _ in struct.iter_unpack("<4e", read(0, 8))]
        mv = read(2, 4)
        reactive = read(3, 1) if row["mask"] else b""
        mask.update(reactive)
        if k == start:
            depth = memoryview(read(1, 4)).cast("f")
            vectors = [struct.unpack_from("<ee", mv, 4 * i) for i in range(0, len(cur), 41)]
            first = dict(depth=[min(depth), max(depth)], luma=[min(cur), max(cur)],
                         mv_median=list(map(statistics.median, zip(*vectors))))
        if last:
            if row["reset"] or row["source"] != last["source"] + 1:
                raise ValueError("history discontinuity")
            # Screen content moves by +J. The previous location adds Jprev - Jcur.
            dx, dy = [b-a for a, b in zip(row["jitter"], last["jitter"])]
            totals.update(errors(prev, cur, mv, dx, dy))
            changed += sum(a != b for a, b in zip(mask_prev, reactive))
            points += min(len(mask_prev), len(reactive))
        prev, mask_prev, last = cur, reactive, row
    n = totals.pop("points", 0)
    if not n:
        raise ValueError("no textured samples")
    return dict(start=start, first=first, mask_top=mask.most_common(5), mask_changed=changed / points if points else None,
                textured=n, mae={k: round(v/n, 6) for k, v in totals.items()})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--crops", action="store_true")
    parser.add_argument("--first", type=int, default=1)
    parser.add_argument("--last", type=int, default=2**63)
    args = parser.parse_args()
    replies = load_replies(args.run / "upscaler-events.jsonl")
    print(json.dumps(summary([v for k, v in sorted(replies.items()) if args.first <= k <= args.last])))
    if args.crops:
        for start in (600, 1200):
            print(json.dumps(burst(args.run / "trace", replies, start)))
