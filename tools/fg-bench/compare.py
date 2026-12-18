#!/usr/bin/env python3
"""Alternate two headless binaries. Keep raw CSVs and report paired run medians."""
import argparse
import csv
from pathlib import Path
from statistics import median
import subprocess
import sys
import time


def measure(binary, mode, args, path):
    with path.open("x") as out, path.with_suffix(".log").open("x") as log:
        cmd = [binary, "360", str(args.pan)]
        if mode != "normal":
            cmd.append(mode)
        cmd += args.extra
        subprocess.run(cmd, stdout=out, stderr=log, check=True, timeout=15)
    with path.open() as f:
        rows = [r for r in csv.DictReader(f) if int(r["frame"]) >= 100 and int(r["mhz"]) == args.mhz]
    if len(rows) < args.min_samples:
        print(f"only {len(rows)} steady clock samples in {path}", file=sys.stderr)
        return None
    return dict(n=len(rows), **{k: median(float(r[k]) for r in rows) for k in rows[0]
                               if k not in ("frame", "mhz")})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("a", type=Path)
    parser.add_argument("b", type=Path)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--pairs", type=int, default=2, choices=(2, 4, 6, 8))
    parser.add_argument("--pan", type=int, default=12, choices=(0, 4, 12, 24))
    parser.add_argument("--mhz", type=int, default=2230,
                        help="only samples at this recorded clock count; clocks are never changed")
    parser.add_argument("--min-samples", type=int, default=130)
    parser.add_argument("--attempts", type=int, default=3)
    modes = ("plain", "normal", "sdk", "jobs")
    parser.add_argument("--mode", default="plain", choices=modes)
    parser.add_argument("--b-mode", choices=modes)
    parser.add_argument("--extra", nargs="*", default=[], choices=("hdr", "sdk"),
                        help="workload flags passed to both binaries")
    a = parser.parse_args()
    a.directory.mkdir()
    runs = []
    for n in range(a.pairs):
        pair = {}
        for label in ("AB" if n % 2 == 0 else "BA"):
            binary, mode = (a.a, a.mode) if label == "A" else (a.b, a.b_mode or a.mode)
            for attempt in range(a.attempts):
                path = a.directory / f"{n+1}{label}-{attempt}.csv"
                pair[label] = measure(binary.resolve(), mode, a, path)
                if pair[label]:
                    break
                time.sleep(3)
            else:
                sys.exit("not enough steady clock samples, stopping")
            print(n+1, label, pair[label]["n"], pair[label]["gpu"], file=sys.stderr)
        runs.append(pair)
        time.sleep(2)
    writer = csv.writer(sys.stdout)
    writer.writerow(["metric", "A", "B", "median_B-A", "min_B-A", "max_B-A"])
    for k in runs[0]["A"]:
        if k not in runs[0]["B"]:
            continue
        x, y = [[p[label][k] for p in runs] for label in "AB"]
        diff = [b-a for a, b in zip(x, y)]
        writer.writerow([k, *map(lambda v: round(v, 6), (median(x), median(y), median(diff), min(diff), max(diff)))])


if __name__ == "__main__":
    main()
