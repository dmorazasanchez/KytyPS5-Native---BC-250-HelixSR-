#!/usr/bin/env python3
"""Compare fixed FG cadence or bracket REWIND publication in a complete P0 trace."""
import argparse
import csv
import sys
from bisect import bisect_left
from collections import defaultdict
from pathlib import Path

from analyze import MS, only, read_trace
from latency import FG_GPU, PRESENT

FG_INPUT, REWIND_SET = 24, 25


def rewinds(events):
    by_address = defaultdict(list)
    for address, *data in events[REWIND_SET]:
        by_address[address].append(data)
    for setters in by_address.values():
        setters.sort()
    seen = only(events[3], lambda r: r[1])
    for parent, gate, stop, _, scan, address, *_ in events[2]:
        observation = seen.get(gate)
        if not observation or observation[0] != parent or not address:
            continue
        invalid, end = observation[2:4]
        if not (0 < scan <= stop <= end and scan <= invalid <= end):
            continue
        setters = by_address[address]
        i = bisect_left(setters, [invalid])
        candidates = []
        for j in range(i, len(setters)):
            if setters[j][0] > end:
                break
            candidates.append(setters[j])
        # Do not attribute a clear/re-set, repeated setter or racing observation.
        lo = hi = matched = enabled = None
        if len(candidates) == 1:
            before, after, valid, match, wake, *_ = candidates[0]
            if valid and before <= after <= end:
                lo, hi = (end - after) / 1000, (end - before) / 1000
                matched, enabled = match, wake
        yield dict(gate=gate, stop_to_seen_us=(end - stop) / 1000, setters=len(candidates),
                   matched=matched, wake_enabled=enabled, set_to_seen_low_us=lo, set_to_seen_high_us=hi)


def cadence(events):
    """Etisare midpoint model using CPU present returns as a proxy for completion."""
    inputs = only(events[FG_INPUT], lambda r: r[0])
    gpu = only(events[FG_GPU], lambda r: r[0])
    history = None
    interval = latency = None
    attempts = sorted(events[PRESENT], key=lambda r: r[1])
    for i, gen in enumerate(attempts[:-1]):
        boundary, before, done, generated, result, *_ = gen
        if not generated:
            continue
        real = attempts[i + 1]
        entry = inputs.get(boundary)
        if (not entry or not boundary or result or real[0] != boundary or real[3] or real[4]
                or not 0 < entry[1] <= before <= done <= real[1] <= real[2]):
            history = None
            continue
        _, arrival, vrr, hz, mode, width, height = entry
        config = entry[2:]
        cost = (done - arrival) / MS
        gap = (arrival - history[1]) / MS if history else 0
        if (not history or history[0] + 2 != i or config != history[2] or not 0 < gap <= 250):
            interval = latency = None
        else:
            interval = gap if interval is None else 0.8 * interval + 0.2 * gap
        target = None
        if interval is not None and vrr:
            floor = max(4, min(25, 1000 / hz + 0.1)) if hz else 8.4
            adjustment = latency - cost if latency is not None else 0
            target = min(50, max(floor, (interval + adjustment) * 0.5))
        if 0 < cost < 100:
            latency = cost if latency is None else 0.9 * latency + 0.1 * cost
        history = i, arrival, config
        yield dict(boundary=boundary, vrr=vrr, hz=hz, vk_mode=mode, width=width, height=height,
                   input_to_generated_return_ms=cost, fg_gpu_ms=gpu[boundary][3] / MS if boundary in gpu else None,
                   generated_call_ms=(done - before) / MS, real_call_ms=(real[2] - real[1]) / MS,
                   generated_to_real_return_ms=(real[2] - done) / MS,
                   input_to_real_return_ms=(real[2] - arrival) / MS, midpoint_proxy_ms=target)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--rewind", action="store_true")
    args = parser.parse_args()
    events, info = read_trace(args.trace)
    if info["holes"] or info["dropped"]:
        parser.error("incomplete trace")
    rows = rewinds(events) if args.rewind else cadence(events)
    writer = None
    for row in rows:
        if writer is None:
            writer = csv.DictWriter(sys.stdout, fieldnames=row)
            writer.writeheader()
        writer.writerow(row)
    if writer is None:
        parser.error("no complete samples with the required P0 extensions")
