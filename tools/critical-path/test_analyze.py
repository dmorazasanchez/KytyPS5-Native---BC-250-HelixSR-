import os
from collections import defaultdict
from pathlib import Path
import tempfile
import unittest

from analyze import (Bounds, Clock, MAGIC, MS, NS, ROW, Span, attribute, delta_ticks,
                     frame_summary, next_stages, read_trace, spans_from, split_gap, thread_windows)


def clock_rows():
    return [(t, t + 200, t // 10, 100_000_000, 1, 0, 0)
            for t in (NS, 2 * NS, 3 * NS, 4 * NS)]


def span(start, end, first, parent=1, frag=1, epoch=0):
    return Span(first, parent, frag, first, first, Bounds(start, start), Bounds(end, end), epoch,
                (0, first, start - 10, start - 8, 2, 1, 0), (start - 30, start - 20), end + 1, start - 15)


def stages(events, sample):
    return next_stages(sample, {r[0]: r for r in events[1]}, {r[1]: r for r in events[4]},
                       {r[1]: r for r in events[2]}, {r[1]: r for r in events[3]}, {})


class AttributionTest(unittest.TestCase):
    def test_partition(self):
        rows = split_gap(0, 20, True, [(0, 5, "title_not_ready"), (5, 10, "translate"),
                                      (8, 15, "publish"), (19, 20, "postpublish")])
        self.assertEqual(rows, [(0, 5, "title_not_ready"), (5, 8, "translate"),
                                (8, 10, "unclassified"), (10, 15, "publish"),
                                (15, 19, "unclassified"), (19, 20, "postpublish")])

    def test_frontier_overlap_and_missing_piece(self):
        rows, overlaps, stats = attribute([span(10, 60, 1), span(20, 35, 2), span(50, 75, 3),
                                           span(95, 110, 5)], defaultdict(list))
        self.assertEqual(rows, [(75, 95, "unclassified")])
        self.assertEqual(overlaps, [(20, 35, "overlap"), (50, 60, "overlap")])
        self.assertEqual(stats["adjacent_gaps"], 0)

    def test_gpu_out_of_order_not_inserted_as_idle(self):
        rows, _, stats = attribute([span(100, 120, 1), span(40, 50, 2), span(150, 160, 3)], defaultdict(list))
        self.assertFalse(rows)
        self.assertEqual(stats["gpu_start_out_of_order"], 1)

    def test_resume_uses_seen_not_enqueue(self):
        events = defaultdict(list, {
            1: [(1, 5, 0, 42, 1000, 6, 0)],
            2: [(1, 2, 62, 1, 61, 0, 0)],
            3: [(1, 2, 86, 92, 0, 0, 0)],
            4: [(1, 2, 92, 95, 0, 0, 0)],
        })
        resumed = span(130, 195, 2, frag=2)
        rows = split_gap(60, 130, True, stages(events, resumed))
        self.assertEqual(rows, [(60, 62, "unclassified"), (62, 86, "rewind_pending"),
                                (86, 92, "unclassified"), (92, 100, "ready_to_translate"),
                                (100, 110, "translate"), (110, 120, "publish"),
                                (120, 122, "unclassified"), (122, 130, "postpublish")])
        events[3].clear()
        labels = {row[2] for row in split_gap(60, 130, True, stages(events, resumed))}
        self.assertNotIn("title_not_ready", labels)
        self.assertNotIn("rewind_pending", labels)
        self.assertNotIn("ready_to_translate", labels)

    def test_title_top_level_and_record_loss(self):
        sample = span(130, 170, 2, 2, 2)
        events = defaultdict(list, {1: [(2, 80, 0, 42, 1000, 82, 0)],
                                    4: [(2, 2, 82, 95, 0, 0, 0)]})
        rows, _, _ = attribute([span(40, 70, 1), sample], events)
        self.assertEqual(rows[0], (70, 80, "title_not_ready"))
        self.assertIn((80, 82, "unclassified"), rows)
        rows, _, _ = attribute([span(40, 70, 1), sample], events, recorder_loss=True)
        self.assertEqual(rows, [(70, 130, "unclassified")])


class ClockTest(unittest.TestCase):
    def test_bracketing_and_missing(self):
        clock = Clock(reversed(clock_rows()))
        mapped = clock.map(220_000_000, Bounds(2 * NS, 3 * NS))
        self.assertEqual(mapped[:2], (0, 220_000_000))
        self.assertLessEqual(mapped[2].low, 2_200_000_000)
        self.assertGreaterEqual(mapped[2].high, 2_200_000_000)
        self.assertIsNone(clock.map(20_000_000, Bounds(1, NS)))
        self.assertIsNone(clock.map(220_000_000, Bounds(2400 * MS, 2500 * MS)))

    def test_measured_rate_not_nominal(self):
        rate = 99_814_000
        rows = [(t * NS, t * NS + 10_000, t * rate, 100_000_000, 1) for t in range(1, 5)]
        clock = Clock(rows)
        self.assertEqual(clock.bad, 0)
        mapped = clock.map(2 * rate + rate // 2, Bounds(2 * NS, 3 * NS))
        self.assertIsNotNone(mapped)
        self.assertLessEqual(mapped[2].low, 2500 * MS)
        self.assertGreaterEqual(mapped[2].high, 2500 * MS)

    def test_wrap_and_reset(self):
        wrap = 2 ** 32
        self.assertEqual(delta_ticks(15, wrap - 15, 32), 30)
        self.assertEqual(delta_ticks(15, (1 << 64) - 15, 64), 30)
        rows = [(NS, NS + 10, wrap - 2_000_000, 100_000_000, 1),
                (1050 * MS, 1050 * MS + 10, 3_000_000, 100_000_000, 1),
                (1100 * MS, 1100 * MS + 10, 99_000, 100_000_000, 1)]
        clock = Clock(rows, bits=32)
        mapped = clock.map(3, Bounds(NS, 1050 * MS))
        self.assertEqual(mapped[:2], (0, wrap + 3))
        self.assertEqual(len(clock.epochs), 2)
        self.assertEqual(clock.bad, 1)

    def test_join_by_id_and_validate_gpu_causality(self):
        events = defaultdict(list, {
            5: [(4, 1, 1, 2200 * MS, 2201 * MS, 0, 2)],
            6: [(4, 15, 2202 * MS, 0, 3, 0, 0)],
            7: [(0, 15, 2203 * MS, 2204 * MS, 1, 5, 0)],
            8: [(4, 2230 * MS, 2205 * MS // 10, 2225 * MS // 10, 0, 8, 1)],
        })
        clock = Clock(clock_rows())
        spans, counts = spans_from(events, clock)
        self.assertEqual(len(spans), 1)
        self.assertEqual(spans[0].chunk, 4)
        self.assertEqual(counts["clock_bad"], 0)
        events[8][0] = (4, 2230 * MS, 2201 * MS // 10, 2225 * MS // 10, 0, 8, 1)
        self.assertEqual(spans_from(events, clock)[1]["clock_bad"], 1)
        events[8].clear()
        self.assertEqual(spans_from(events, clock)[1]["missing_sample"], 1)


class RecorderTest(unittest.TestCase):
    def test_uncommitted_record_and_capacity(self):
        path = Path(os.environ["P0_TEST_DIR"])
        with tempfile.NamedTemporaryFile(dir=path, delete=False) as stream:
            stream.write(ROW.pack(MAGIC, 1, 4, 5, NS, 10, 1, ROW.size))
            stream.write(ROW.pack(10, NS, 0, 0, 0, 0, 0, 0))
            stream.write(bytes(ROW.size))
            stream.write(ROW.pack(10, 2 * NS, 0, 0, 0, 0, 0, 0))
        data, info = read_trace(Path(stream.name))
        self.assertEqual((info["records"], info["holes"], info["dropped"]), (2, 1, 2))
        self.assertEqual([r[0] for r in data[10]], [NS, 2 * NS])

    def test_compiled_wait_scope_excludes_nested_wait(self):
        path = Path(os.environ["P0_TEST_DIR"]) / "on/critical-path.p0"
        events, hdr = read_trace(path)
        self.assertEqual(hdr["holes"], 0)
        hot = thread_windows(events, 0, 2**64 - 1)[0]
        self.assertEqual(hot["guest_id"], 42)
        self.assertGreater(hot["waits"]["condvar"]["wall_ms"], 5)
        self.assertEqual(hot["waits"]["condvar"]["calls"], 1)
        self.assertEqual(hot["waits"]["semaphore"]["polls"], 1)
        self.assertEqual(hot["waits"]["futex"]["polls"], 1)
        self.assertEqual(hot["waits"]["futex"]["calls"], 0)
        self.assertNotIn("mutex", hot["waits"])

    def test_frame_summary(self):
        rows = [(i / 30, 1000 / 30) for i in range(600)]
        stats = frame_summary(rows)
        self.assertAlmostEqual(stats["worst_10s"]["fps"], 30, delta=0.1)
        self.assertEqual(stats["n"], 600)


if __name__ == "__main__":
    unittest.main()
