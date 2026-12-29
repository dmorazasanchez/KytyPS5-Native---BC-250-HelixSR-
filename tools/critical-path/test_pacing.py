import unittest
from collections import defaultdict

from pacing import FG_GPU, FG_INPUT, MS, PRESENT, REWIND_SET, cadence, rewinds


class PacingTest(unittest.TestCase):
    def trace(self, hz=120, vrr=1):
        events = defaultdict(list)
        for b, arrival, cost in [(1, 10, 4), (2, 48, 4), (3, 86, 10), (4, 400, 4)]:
            events[FG_INPUT].append((b, arrival*MS, vrr, hz, 2, 3840, 2160))
            events[FG_GPU].append((b, 0, 0, 3*MS))
            t = (arrival + cost)*MS
            events[PRESENT].extend([(b, t-MS, t, 1, 0, b*2, 3),
                                    (b, t+17*MS, t+18*MS, 0, 0, b*2+1, 3)])
        return events

    def test_midpoint(self):
        rows = list(cadence(self.trace()))
        self.assertEqual([r["midpoint_proxy_ms"] for r in rows], [None, 19, 16, None])
        self.assertEqual(rows[1]["generated_to_real_return_ms"], 18)
        self.assertEqual(rows[1]["fg_gpu_ms"], 3)
        self.assertAlmostEqual(list(cadence(self.trace(60)))[2]["midpoint_proxy_ms"], 1000/60 + 0.1)
        self.assertTrue(all(r["midpoint_proxy_ms"] is None for r in cadence(self.trace(vrr=0))))

    def test_failed_or_reused_pair(self):
        events = self.trace()
        events[PRESENT][3] = (2, 60*MS, 61*MS, 0, 1, 5, 3)
        events[FG_INPUT].append(events[FG_INPUT][-1])
        rows = list(cadence(events))
        self.assertEqual([r["boundary"] for r in rows], [1, 3])
        self.assertIsNone(rows[-1]["midpoint_proxy_ms"])

    def test_rewind(self):
        events = defaultdict(list)
        events[2] = [(1, 2, 500, 1, 300, 123)]
        events[3] = [(1, 2, 800, 9000)]
        events[REWIND_SET] = [(123, 1000, 2000, 1, 1, 1), (456, 4000, 5000, 1, 0, 1)]
        row, = rewinds(events)
        self.assertEqual((row["set_to_seen_low_us"], row["set_to_seen_high_us"]), (7, 8))
        events[REWIND_SET].append((123, 3000, 4000, 1, 1, 1))
        self.assertIsNone(next(rewinds(events))["matched"])
        events[REWIND_SET] = []
        self.assertEqual(next(rewinds(events))["setters"], 0)
