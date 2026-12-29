#!/usr/bin/env python3
"""Real-frame timing proxies from P0. The poll association is temporal, not causal."""
import argparse
from bisect import bisect_right
from collections import Counter
import csv
from pathlib import Path
import sys

from analyze import Clock, MS, only, read_trace, spans_from

PAD, BOUNDARY, PRESENT, FG_GPU, DYNAMIC, SUBMIT = range(18, 24)


def frames(events, handle=None):
    polls = sorted((t, guest, pad) for t, guest, pad, *_ in events[PAD]
                   if t and (handle is None or pad == handle))
    times = [p[0] for p in polls]
    boundaries = only(events[BOUNDARY], lambda r: r[0])
    translations = only(events[5], lambda r: r[0])
    enqueues = only(events[1], lambda r: r[0])
    spans, _ = spans_from(events, Clock(events[9]))
    gpu = {s.chunk: s for s in spans}
    fg = only(events[FG_GPU], lambda r: r[0])
    submits = only(events[SUBMIT], lambda r: r[0])
    seen, generated = set(), {}
    for boundary, before, after, synthetic, result, tick, images in sorted(events[PRESENT], key=lambda r: r[1]):
        if result or not boundary or before > after or boundary in seen:
            continue
        if synthetic:
            generated[boundary] = before
            continue
        seen.add(boundary)
        link = boundaries.get(boundary)
        trans = translations.get(link[1]) if link else None
        if not trans or trans[5] != 0 or not trans[6]:
            continue
        chunk, parent, _, start, end, *_ = trans
        enq = enqueues.get(parent)
        if not enq or not 0 < enq[1] <= enq[5] <= start <= end <= before:
            continue
        t = enq[1]
        i = bisect_right(times, t) - 1
        span = gpu.get(chunk)
        submit = submits.get(tick)
        if submit and not t <= submit[1] <= submit[2] <= before:
            submit = None
        yield dict(boundary=boundary, chunk=chunk, poll_guest=polls[i][1] if i >= 0 else None,
                   handle=polls[i][2] if i >= 0 else None, poll_ns=times[i] if i >= 0 else None,
                   enqueue_ns=t, present_ns=before, image_count=images,
                   poll_to_enqueue_ms=(t - times[i]) / MS if i >= 0 else None,
                   poll_to_real_present_ms=(before - times[i]) / MS if i >= 0 else None,
                   enqueue_to_gpu_start_ms=(span.start.mid - t) / MS if span else None,
                   gpu_end_after_enqueue_ms=(span.end.mid - t) / MS if span else None,
                   gpu_end_uncertainty_width_ms=span.end.width / MS if span else None,
                   fg_gpu_ms=fg[boundary][3] / MS if boundary in fg else None,
                   submit_ms=(submit[2] - submit[1]) / MS if submit else None,
                   unretired_tick_upper_bound=tick - submit[3] if submit and tick >= submit[3] else None,
                   generated_to_real_ms=(before - generated[boundary]) / MS if boundary in generated else None,
                   present_call_ms=(after - before) / MS)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--handle", type=int)
    args = parser.parse_args()
    events, info = read_trace(args.trace)
    if info["holes"] or info["dropped"]:
        parser.error("incomplete trace, shorten capture or increase recorder capacity")
    rows = list(frames(events, args.handle))
    print("real joins", len(rows), "of", len(events[PRESENT]), "present attempts, dynamic delay/buffer counts",
          Counter(r[2:4] for r in events[DYNAMIC]), file=sys.stderr)
    if not rows:
        parser.error("no tagged real presents joined to main-queue DCBs")
    out = csv.DictWriter(sys.stdout, fieldnames=rows[0])
    out.writeheader()
    out.writerows(rows)
