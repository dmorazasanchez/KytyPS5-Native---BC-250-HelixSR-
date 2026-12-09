#!/usr/bin/env python3
"""Read Kyty P0 v1 traces and optional legacy frame, host and log samples."""
import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
import csv
from dataclasses import dataclass
import json
import math
import mmap
from pathlib import Path
import re
import struct
from statistics import median

NS = 1_000_000_000
MS = 1_000_000
MAGIC = 0x315041505954594B
ROW = struct.Struct("<8Q")
WAIT_NAMES = ("futex", "equeue", "mutex", "condvar", "semaphore", "sleep",
              "flip", "vblank", "apr", "amm", "event_flag")


def read_trace(path):
    events = defaultdict(list)
    with path.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        magic, version, capacity, written, origin, pid, every, size = ROW.unpack_from(data)
        if (magic, version, size) != (MAGIC, 1, ROW.size) or not 1 < capacity <= len(data) // size:
            raise ValueError("invalid or unsupported P0 header")
        complete = min(capacity - 1, written)
        holes = 0
        for offset in range(size, size * (complete + 1), size):
            event, *values = ROW.unpack_from(data, offset)
            if event == 0:
                holes += 1
            else:
                events[event].append(tuple(values))
    return events, {"origin_ns": origin, "pid": pid, "gpu_every": every,
                    "records": complete - holes, "holes": holes, "dropped": max(0, written - complete)}


def delta_ticks(after, before, bits):
    half = 1 << (bits - 1)
    return ((after - before + half) % (half * 2)) - half


@dataclass(frozen=True)
class Bounds:
    low: int
    high: int

    @property
    def mid(self):
        return (self.low + self.high) // 2

    @property
    def width(self):
        return self.high - self.low


class Clock:
    """Each point must fit two nearby ioctl brackets in one continuous counter epoch."""

    max_age = 3 * NS
    nominal_tolerance_ppm = 5000
    interpolation_ppm = 100
    max_ioctl = MS

    def __init__(self, rows, bits=64):
        self.epochs = []
        self.bad = 0
        self.failed_ioctls = 0
        self.bits = bits
        epoch = []
        last_after = 0
        for before, after, raw, hz, ok, *_ in sorted(rows):
            if not ok:
                self.failed_ioctls += 1
            if (not ok or not 0 < before <= after or after - before > self.max_ioctl
                    or hz != 100_000_000 or raw >= 1 << bits or before < last_after):
                self.bad += 1
                continue
            last_after = after
            x = raw
            if epoch:
                prev_x, prev_raw, prev_before, prev_after = epoch[-1]
                step = delta_ticks(raw, prev_raw, self.bits)
                duration = step * 10
                error = self.error(duration, self.nominal_tolerance_ppm)
                if (step <= 0 or before - prev_after > self.max_age
                        or duration + error < before - prev_after or duration - error > after - prev_before):
                    self.bad += 1
                    self.epochs.append(epoch)
                    epoch = []
                else:
                    # Reject discontinuities in successive measured rates, allowing the ioctl brackets.
                    if len(epoch) >= 2:
                        old_x, _, old_before, old_after = epoch[-2]
                        prev_ticks = prev_x - old_x
                        prev_lo = prev_before - old_after
                        prev_hi = prev_after - old_before
                        this_lo = before - prev_after
                        this_hi = after - prev_before
                        if min(prev_lo, this_lo) <= 0 or (this_lo * prev_ticks > prev_hi * step * (1 + self.interpolation_ppm / 1e6) or this_hi * prev_ticks < prev_lo * step * (1 - self.interpolation_ppm / 1e6)):
                            self.bad += 1
                            self.epochs.append(epoch)
                            epoch = []
                    if epoch:
                        x = prev_x + step
            epoch.append((x, raw, before, after))
        if epoch:
            self.epochs.append(epoch)
        self.indexes = [[row[0] for row in epoch] for epoch in self.epochs]
        self.cpu_indexes = [[(row[2] + row[3]) // 2 for row in epoch] for epoch in self.epochs]

    def covers(self, lo, hi):
        return any(len(epoch) >= 2 and epoch[0][2] <= lo <= hi <= epoch[-1][3]
                   for epoch in self.epochs)

    @staticmethod
    def error(duration, ppm):
        return (abs(duration) * ppm + 999_999) // 1_000_000 + 10

    def map(self, raw, possible):
        candidates = []
        for epoch_id, (epoch, ticks, cpu) in enumerate(zip(self.epochs, self.indexes, self.cpu_indexes)):
            if (len(epoch) < 2 or possible.high < epoch[0][2] or possible.low > epoch[-1][3]):
                continue
            near = min(len(epoch) - 1, bisect_right(cpu, possible.mid))
            x = ticks[near] + delta_ticks(raw, epoch[near][1], self.bits)
            if not ticks[0] <= x <= ticks[-1]:
                continue
            right = min(len(epoch) - 1, bisect_right(ticks, x))
            left = right - 1
            # Interpolate between actual bracketed anchors, not nominal 100 MHz.
            # Integer arithmetic preserves precision on long-running monotonic clocks.
            t0, _, b0, a0 = epoch[left]
            t1, _, b1, a1 = epoch[right]
            denom = t1 - t0
            if denom <= 0 or a1 - b0 > self.max_age:
                continue
            weight = x - t0
            if not 0 <= weight <= denom:
                continue
            lower = (b0 * (denom - weight) + b1 * weight) // denom
            upper = (a0 * (denom - weight) + a1 * weight + denom - 1) // denom
            # Conditional uncertainty allowance for unobserved between-anchor drift.
            err = self.error(min(weight, denom - weight) * (a1 - b0) // denom, self.interpolation_ppm)
            low, high = max(possible.low, lower - err), min(possible.high, upper + err)
            if low <= high:
                candidates.append((epoch_id, x, Bounds(low, high)))
        return candidates[0] if len(candidates) == 1 else None


@dataclass
class Span:
    chunk: int
    parent: int
    fragment: int
    first: int
    last: int
    start: Bounds
    end: Bounds
    epoch: int
    handoff: tuple
    translate: tuple
    tracker: int
    append: int


def only(rows, key):
    """Exclude overlapping/conflicting duplicate definitions instead of guessing."""
    result = {}
    repeats = set()
    for row in rows:
        k = key(row)
        if k in result:
            repeats.add(k)
        result[k] = row
    for k in repeats:
        del result[k]
    return result


def spans_from(events, clock, outcomes=None):
    stats = Counter()
    appends = defaultdict(list)
    handoffs = only(events[7], lambda r: r[:2])
    translations = only(events[5], lambda r: r[0])
    trackers = only(events[8], lambda r: r[0])
    for chunk, piece, at, ring, flags, *_ in events[6]:
        if ring == 0:
            appends[chunk].append((piece, at, flags))
            stats["held_pieces"] += bool(flags & 4)
    spans = []

    def result(kind, timestamp):
        stats[kind] += 1
        if outcomes is not None:
            outcomes.append((timestamp, kind))

    for chunk, trans in translations.items():
        _, parent, fragment, t0, t1, queue, status = trans
        if status <= 1 or queue != 0:
            continue
        stats["sampled"] += 1
        pieces = sorted(appends.get(chunk, []))
        tracker = trackers.get(chunk)
        if (not pieces or not (pieces[0][2] & 1 and pieces[-1][2] & 2) or tracker is None):
            result("missing_sample", t0)
            continue
        first, append, _ = pieces[0]
        handoff = handoffs.get((0, first))
        if handoff is None or any((0, piece) not in handoffs for piece, *_ in pieces):
            result("missing_sample", t0)
            continue
        _, _, before, after, kind, _, _ = handoff
        _, done, begin_tick, end_tick, slot, _, pair = tracker
        if not begin_tick or not end_tick:
            result("missing_gpu_tick", t0)
            continue
        tail = handoffs[(0, pieces[-1][0])][2]
        if (not 0 < t0 <= t1 <= append <= before <= after or not before <= tail <= done
                or kind not in (1, 2) or slot != 0 or pair + 1 != status
                or any(not at <= handoffs[(0, p)][2] <= handoffs[(0, p)][3]
                       or handoffs[(0, p)][4] not in (1, 2) for p, at, _ in pieces)):
            result("invalid_order", t0)
            continue
        start = clock.map(begin_tick, Bounds(before, done))
        end = clock.map(end_tick, Bounds(tail, done))
        if start is None or end is None:
            result("clock_bad" if clock.covers(before, done) else "missing_calibration", t0)
            continue
        if start[0] != end[0] or end[1] < start[1]:
            result("clock_bad", t0)
            continue
        result("valid", t0)
        spans.append(Span(chunk, parent, fragment, first, pieces[-1][0], start[2], end[2],
                          start[0], handoff, (t0, t1), done, append))
    return sorted(spans, key=lambda span: span.first), stats


def split_gap(low, high, capacity, stages):
    """Return mutually exclusive slices. Multiple plausible stages stay unclassified."""
    if high <= low:
        return []
    if not capacity:
        return [(low, high, "unclassified")]
    valid = [(max(low, a), min(high, b), kind) for a, b, kind in stages if b > a and a < high and b > low]
    cuts = sorted({low, high} | {tick for a, b, _ in valid for tick in (a, b)})
    result = []
    for a, b in zip(cuts, cuts[1:]):
        labels = {kind for lo, hi, kind in valid if lo <= a and b <= hi}
        result.append((a, b, labels.pop() if len(labels) == 1 else "unclassified"))
    return result


def next_stages(span, enqueues, fragments, stops, rewinds, prep):
    fragment = fragments.get(span.fragment)
    enqueue = enqueues.get(span.parent)
    if fragment is None or enqueue is None:
        return []
    parent, frag, ready, picked, queue, blocker, *_ = fragment
    _, enq_before, _, _, _, enq_after, _ = enqueue
    start, end = span.translate
    _, _, hand0, hand1, method, *_ = span.handoff
    if (parent != span.parent or queue != 0 or not 0 < enq_before <= enq_after <= picked <= start <= end
            or (ready and not enq_after <= ready <= picked)):
        return []
    stages = [(start, end, "translate"), (end, hand0, "publish"),
              (hand1, span.start.low, "postpublish")]
    observed_gate = blocker or frag
    stop = stops.get(observed_gate)
    seen = rewinds.get(observed_gate)
    if stop and seen:
        _, _, stop_at, _, scan_at, *_ = stop
        _, _, last_invalid, seen_at, *_ = seen
        if (not 0 < scan_at <= stop_at <= seen_at == ready or not scan_at <= last_invalid <= seen_at
                or (not blocker and (stop[0] != parent or seen[0] != parent))):
            return stages
        stages.append((max(stop_at, enq_after), last_invalid, "rewind_pending"))
    elif ready and frag == parent and ready == enq_after:
        stages.append((0, enq_before, "title_not_ready"))
    else:
        # A continuation with missing readiness provenance cannot use its parent's enqueue.
        ready = 0
    if ready:
        prep0, prep1 = prep.get(frag, (0, 0))
        if picked <= prep0 <= prep1 <= start:
            stages.extend([(ready, prep0, "ready_to_translate"), (prep0, prep1, "translate"),
                           (prep1, start, "ready_to_translate")])
        else:
            stages.append((ready, start, "ready_to_translate"))
    return stages


def attribute(spans, events, recorder_loss=False):
    enqueues = only(events[1], lambda r: r[0])
    fragments = only(events[4], lambda r: r[1])
    stops = only(events[2], lambda r: r[1])
    seen = only(events[3], lambda r: r[1])
    prep = {k: row[1:3] for k, row in only(events[16], lambda r: r[0]).items()}
    fallback = sorted(r[1] for r in events[14] if r[2] == 5 and r[3] == 0)
    intervals, overlaps = [], []
    counters = Counter()
    front = None
    front_end = None
    last_start = None
    frontier_last_piece = 0
    for span in spans:
        if front is None or span.epoch != front.epoch:
            front = span
            front_end = span.end
            last_start = span
            frontier_last_piece = span.last
            continue
        if span.start.high < last_start.start.low:
            counters["gpu_start_out_of_order"] += 1
            # The pair across this discontinuity has no safe predecessor.
            front = None
            continue
        last_start = span
        if span.start.low > front_end.high:
            nearest_fallback = bisect_right(fallback, front_end.low)
            dropped_work = nearest_fallback < len(fallback) and fallback[nearest_fallback] < span.start.high
            covered = span.first == frontier_last_piece + 1 and not recorder_loss and not dropped_work
            intervals.extend(split_gap(front_end.high, span.start.low, covered,
                                       next_stages(span, enqueues, fragments, stops, seen, prep)))
            counters["gaps"] += 1
            counters["adjacent_gaps"] += covered
            if covered:
                # The two uncertain gap edges are disjoint from the guaranteed gap.
                intervals.extend(split_gap(front_end.low, front_end.high, False, ()))
                intervals.extend(split_gap(span.start.low, span.start.high, False, ()))
                counters["uncertainty_ns"] += front_end.width + span.start.width
        elif span.start.high < front_end.low:
            overlaps.append((span.start.high, min(front_end.low, span.end.low), "overlap"))
            counters["overlapping_spans"] += 1
        else:
            intervals.extend(split_gap(front_end.high, span.start.high, False, ()))
            counters["uncertain_contacts"] += 1
        front_end = Bounds(max(span.end.low, front_end.low), max(span.end.high, front_end.high))
        frontier_last_piece = max(frontier_last_piece, span.last)
    return exclusive(intervals), overlaps, counters


def exclusive(intervals):
    """Emit disjoint totals even when uncertainty edges touch several short spans."""
    changes = defaultdict(Counter)
    for a, b, label in intervals:
        if b > a:
            changes[a][label] += 1
            changes[b][label] -= 1
    active = Counter()
    result = []
    last = None
    for at, diff in sorted(changes.items()):
        kinds = [key for key, count in active.items() if count]
        if last is not None and kinds:
            kind = kinds[0] if len(kinds) == 1 else "unclassified"
            if result and result[-1][1:] == (last, kind):
                result[-1] = (result[-1][0], at, kind)
            else:
                result.append((last, at, kind))
        active.update(diff)
        last = at
    return result


def percentiles(values):
    seq = sorted(values)
    if not seq:
        return None
    return {"n": len(seq), **{f"p{q}": seq[max(0, math.ceil(len(seq) * q / 100) - 1)] for q in (50, 95, 99)}}


def frame_summary(frames):
    if not frames:
        return None
    times = [round(t * NS) for t, _ in frames]
    stats = percentiles(ms for _, ms in frames)
    stats["over_33_4_pct"] = 100 * sum(ms > 33.4 for _, ms in frames) / len(frames)
    worst = None
    for index, timestamp in enumerate(times):
        endpoint = timestamp + 10 * NS
        if endpoint > times[-1] + 1:
            break
        fps = (bisect_right(times, endpoint + 1) - index - 1) / 10
        if worst is None or fps < worst["fps"]:
            worst = {"start_s": timestamp / NS, "end_s": endpoint / NS, "fps": fps}
    stats["worst_10s"] = worst
    return stats


def overlap_sum(ranges, lo, hi):
    end = lo
    total = 0
    for a, b in sorted(ranges):
        start, stop = max(a, end), min(b, hi)
        if start < stop:
            total += stop - start
            end = stop
    return total


def thread_windows(events, lo, hi):
    names = {row[0]: (row[1], struct.pack("<4Q", *row[3:7]).split(b"\0")[0].decode("utf-8", "replace"))
             for row in sorted(events[11], key=lambda row: row[2]) if row[2] <= hi}
    cpu = defaultdict(list)
    for guest, _, timestamp, ticks, width, *_ in events[12]:
        cpu[guest].append((timestamp, ticks, width))
    wait = defaultdict(dict)
    for guest, timestamp, kind, wall, ticks, count, polls in events[13]:
        if kind < len(WAIT_NAMES):
            wait[(guest, timestamp)][kind] = (wall, ticks, count, polls)
    ranked = []
    for guest, samples in cpu.items():
        samples = sorted(set(samples))
        selected = [(t, c, u) for t, c, u in samples if lo <= t <= hi]
        if len(selected) < 2:
            continue
        a, c0, u0 = selected[0]
        b, c1, u1 = selected[-1]
        if not (a < b and 0 <= c1 - c0 <= b - a + u0 + u1):
            continue
        totals = {}
        for kind, after in wait.get((guest, b), {}).items():
            before = wait.get((guest, a), {}).get(kind, (0, 0, 0, 0))
            dw, dc, dn, dp = (x - y for x, y in zip(after, before))
            if min(dw, dc, dn, dp) >= 0:
                totals[WAIT_NAMES[kind]] = {"wall_ms": dw / MS, "cpu_ms": dc / MS, "calls": dn, "polls": dp}
        wall = sum(row["wall_ms"] for row in totals.values())
        wait_cpu = sum(row["cpu_ms"] for row in totals.values())
        tid, name = names.get(guest, (None, ""))
        cpu_ms = (c1 - c0) / MS
        ranked.append({"guest_id": guest, "tid": tid, "name": name, "covered_ms": (b - a) / MS,
                       "sample_start_ns": a, "sample_end_ns": b, "cpu_ms": cpu_ms,
                       "cpu_pct": 100 * (c1 - c0) / (b - a), "waits": totals,
                       "inside_wait_offcpu_est_ms": max(0, wall - wait_cpu),
                       "cpu_outside_instrumented_wait_ms": max(0, cpu_ms - wait_cpu)})
    return sorted(ranked, key=lambda r: r["cpu_ms"], reverse=True)[:5]


def json_rows(path):
    if path:
        with path.open() as stream:
            for line in stream:
                try:
                    row = json.loads(line)
                    if isinstance(row, dict):
                        yield row
                except json.JSONDecodeError:
                    continue


def old_frames(path, time_key, origin=0):
    rows = []
    if path:
        with path.open(newline="") as stream:
            reader = csv.DictReader(stream)
            for row in reader:
                try:
                    t, ms = float(row[time_key]) - origin, float(row["interval_ms"])
                    if None not in row.values() and math.isfinite(t) and math.isfinite(ms) and ms > 0:
                        if not rows or t > rows[-1][0]:
                            rows.append((t, ms))
                except (KeyError, ValueError, TypeError):
                    continue
    return rows


def host_stats(host, lo, hi, pid=None):
    rows = [r for r in host if lo <= r.get("monotonic", 0) <= hi and (pid is None or r.get("pid") == pid)]
    totals = defaultdict(lambda: [0, 0, 0.0])
    psi = []
    previous = {}
    for row in rows:
        schema = row.get("task_schema", [])
        now = row["monotonic"]
        pressure = re.search(r"some avg10=([\d.]+)", str(row.get("pressure", {}).get("cpu", "")))
        if pressure:
            psi.append(float(pressure[1]))
        current = {}
        for raw in row.get("tasks", []):
            task = dict(zip(schema, raw))
            tid, run, rq = (task.get(k) for k in ("tid", "run_ns", "runqueue_wait_ns"))
            if not all(isinstance(v, int) for v in (tid, run, rq)):
                continue
            current[tid] = (run, rq, now)
            if tid in previous:
                run0, rq0, t0 = previous[tid]
                if run >= run0 and rq >= rq0 and now > t0:
                    out = totals[tid]
                    out[0] += run - run0
                    out[1] += rq - rq0
                    out[2] += now - t0
        previous = current
    top = sorted(totals.items(), key=lambda item: item[1][0], reverse=True)[:5]
    return {"samples": len(rows), "psi_cpu_some_avg10": median(psi) if psi else None,
            "top_host_tids": [{"tid": tid, "cpu_pct": run / (NS * dt) * 100,
                               "runqueue_pct": rq / (NS * dt) * 100} for tid, (run, rq, dt) in top]}


def log_stats(rows, lo, hi):
    out = defaultdict(list)
    for row in rows:
        if not lo <= row.get("monotonic", 0) <= hi:
            continue
        line = str(row.get("line", ""))
        if "[u1-stats]" not in line:
            continue
        for kind, p50, p90 in re.findall(r"(amm|apr)-submit n=\d+ p50<([\d.]+) p90<([\d.]+)", line):
            out[kind + "_p50_bucket_ms"].append(float(p50))
            out[kind + "_p90_bucket_ms"].append(float(p90))
        match = re.search(r"page-table wait ([\d.]+) ms/s", line)
        if match:
            out["page_table_wait_ms_per_s"].append(float(match[1]))
    return dict(out)


def legacy_window(path, origin, lo, hi):
    if not path:
        return None
    with path.open(newline="") as stream:
        chosen = []
        for row in csv.DictReader(stream):
            try:
                if None not in row.values() and lo <= float(row["t_s"]) - origin < hi:
                    chosen.append(tuple(float(row[k]) for k in
                                        ("gfx_gpu_ms", "gfx_title_wait_ms", "translate_ms", "interval_ms")))
            except (KeyError, ValueError, TypeError):
                continue
    if not chosen:
        return None
    span, wait, trans, interval = map(sum, zip(*chosen))
    return {"frames": len(chosen), "fps": len(chosen) / (hi - lo), "span_sum_over_frame_intervals": span / interval,
            "idle_lower_bound_ms_per_frame_approx": max(0, interval - span) / len(chosen),
            "title_gpu_wait_ms_per_frame": wait / len(chosen), "translate_ms_per_frame": trans / len(chosen)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("trace", "frames", "flips", "host", "log"):
        parser.add_argument("--" + name, type=Path)
    parser.add_argument("--start", type=float, default=60, help="first run-relative second to include")
    parser.add_argument("--end", type=float, help="exclusive final run-relative second")
    parser.add_argument("--origin", type=float, help="CLOCK_MONOTONIC seconds for elapsed zero")
    args = parser.parse_args()
    if not any((args.trace, args.frames, args.flips, args.host, args.log)):
        parser.error("provide a trace or legacy inputs")
    events, header = read_trace(args.trace) if args.trace else (defaultdict(list), {})
    host = list(json_rows(args.host))
    log = list(json_rows(args.log))
    origin = args.origin
    if origin is None:
        marks = [r["monotonic"] - r["elapsed"] for r in host + log if "monotonic" in r and "elapsed" in r]
        origin = median(marks) if marks else header.get("origin_ns", 0) / NS
        if origin == 0 and args.flips:
            with args.flips.open(newline="") as stream:
                origin = float(next(csv.DictReader(stream))["t_s"])
    legacy_flips = old_frames(args.flips, "t_s", origin)
    frame_file = old_frames(args.frames, "flip_t_s")
    flip_marks = sorted({r[0] for r in events[10]})
    p0_frames = [(now / NS - origin, (now - prev) / MS) for prev, now in zip(flip_marks, flip_marks[1:])]
    aligned = p0_frames or legacy_flips
    selected_frames = aligned or frame_file
    end = args.end if args.end is not None else (selected_frames[-1][0] if selected_frames else args.start)
    clock = Clock(events[9])
    outcomes = []
    spans, sample_stats = spans_from(events, clock, outcomes)
    slices, overlaps, gap_stats = attribute(spans, events, bool(header.get("holes") or header.get("dropped")))
    start_ns, end_ns = round((origin + args.start) * NS), round((origin + end) * NS)
    windows = []
    overall = frame_summary([(t, ms) for t, ms in selected_frames if args.start <= t <= end])
    definite_spans = [(span.start.high, span.end.low) for span in spans]
    ranges = [(lo, min(lo + 10, end), "regular") for index in range(math.ceil(max(0, end - args.start) / 10))
              for lo in (args.start + index * 10,)]
    if overall and overall["worst_10s"] and aligned:
        worst = overall["worst_10s"]
        ranges.append((worst["start_s"], worst["end_s"], "worst_10s"))
    for lo, hi, kind in ranges:
        lo_ns, hi_ns = round((origin + lo) * NS), round((origin + hi) * NS)
        buckets = {kind: overlap_sum(((a, b) for a, b, k in slices if k == kind), lo_ns, hi_ns) / MS
                   for kind in ("title_not_ready", "rewind_pending", "ready_to_translate",
                                "translate", "publish", "postpublish", "unclassified")}
        total = sum(buckets.values())
        unclassified = buckets["unclassified"]
        in_window = [span for span in spans if lo_ns <= span.start.mid < hi_ns]
        observed = overlap_sum(definite_spans, lo_ns, hi_ns) / MS
        covered = overlap_sum(definite_spans + [(a, b) for a, b, _ in slices], lo_ns, hi_ns) / MS
        rows_here = [(t, ms) for t, ms in aligned if lo <= t < hi]
        outcome_counts = Counter(result for stamp, result in outcomes if lo_ns <= stamp < hi_ns)
        outcome_count = sum(outcome_counts.values())
        threads = thread_windows(events, lo_ns, hi_ns)
        for thread in threads:
            n = bisect_right(flip_marks, thread["sample_end_ns"]) - bisect_right(flip_marks, thread["sample_start_ns"])
            thread["flips"] = n
            thread["cpu_ms_per_flip"] = thread["cpu_ms"] / n if n else None
        windows.append({
            "start_s": lo, "end_s": hi, "kind": kind, "gap_candidate_ms": buckets if args.trace else None,
            "classified_candidate_pct": 100 * (total - unclassified) / total if total else None,
            "overlap_ms": overlap_sum(((a, b) for a, b, _ in overlaps), lo_ns, hi_ns) / MS,
            "frames": len(rows_here),
            "frame_ms": percentiles(ms for _, ms in rows_here),
            "observed_gfx_span_union_ms": observed,
            "window_without_span_or_gap_bound_ms": max(0, (hi - lo) * 1000 - covered),
            "valid_gpu_spans": len(in_window),
            "gpu_sample_outcomes_by_translate_start": dict(outcome_counts),
            "clock_bad_pct": 100 * outcome_counts["clock_bad"] / outcome_count if outcome_count else None,
            "gpu_bound_width_ms": percentiles(v.width / MS for s in in_window for v in (s.start, s.end)),
            "gpu_end_to_tracker_midpoint_ms": percentiles((s.tracker - s.end.mid) / MS for s in in_window),
            "eop_flip_observer_to_dispatch_ms": percentiles((r[2] - r[1]) / MS for r in events[17]
                                                            if lo_ns <= r[1] < hi_ns and r[1] <= r[2]),
            "hot_guest_threads": threads, "host": host_stats(host, origin + lo, origin + hi, header.get("pid")),
            "ampr_log_buckets": log_stats(log, origin + lo, origin + hi),
            "legacy_gfx": legacy_window(args.flips, origin, lo, hi),
        })
    sample_stats["valid"] = len(spans)
    for field in ("sampled", "missing_sample", "missing_gpu_tick", "missing_calibration", "invalid_order", "clock_bad"):
        sample_stats.setdefault(field, 0)
    output = {"origin_monotonic_s": origin, "trace": header or None, "validation": dict(sample_stats),
              "unobserved_by_code": dict(Counter(r[2] for r in events[14])),
              "clock": {"anchors": len(events[9]), "epochs": len(clock.epochs),
                        "bad_calibrations": clock.bad, "failed_ioctls": clock.failed_ioctls,
                        "clock_bad": sample_stats["clock_bad"] + gap_stats["gpu_start_out_of_order"],
                        "clock_bad_pct_of_sampled": (100 * (sample_stats["clock_bad"] + gap_stats["gpu_start_out_of_order"])
                                                     / sample_stats["sampled"] if sample_stats["sampled"] else None)},
              "gap_validation": dict(gap_stats),
              "gap_category_slice_ms": {kind: percentiles((min(b, end_ns) - max(a, start_ns)) / MS
                                                         for a, b, k in slices
                                                         if k == kind and a < end_ns and b > start_ns)
                                        for kind in sorted({k for _, _, k in slices})},
              "gpu_span_midpoint_ms": percentiles((s.end.mid - s.start.mid) / MS for s in spans
                                                 if start_ns <= s.start.mid < end_ns),
              "frames": overall,
              "frame_clock": "p0_monotonic" if p0_frames else "legacy_monotonic" if legacy_flips else "frame_file_relative",
              "standalone_frame_file": frame_summary([(t, ms) for t, ms in frame_file if args.start <= t <= end]),
              "windows": windows}
    print(json.dumps(output, indent=2, allow_nan=False))


if __name__ == "__main__":
    main()
