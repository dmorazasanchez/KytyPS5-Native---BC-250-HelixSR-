import unittest
from collections import defaultdict

from latency import BOUNDARY, FG_GPU, PAD, PRESENT, SUBMIT, frames, MS


class LatencyTest(unittest.TestCase):
    def setUp(self):
        e = self.e = defaultdict(list)
        e[PAD] = [(2*MS, 1, 1), (6*MS, 2, 2), (11*MS, 3, 1)]
        e[1] = [(4, 10*MS, 0, 5, 800, 10*MS, 0)]
        e[5] = [(6, 4, 4, 12*MS, 13*MS, 0, 1)]
        e[BOUNDARY] = [(7, 6)]
        e[FG_GPU] = [(7, 650, 200650, 2*MS, 45*MS)]
        e[SUBMIT] = [(9, 29*MS, 30*MS, 7)]
        e[PRESENT] = [(7, 15*MS, 16*MS, 1, 0, 8, 3), (7, 28*MS, 29*MS, 0, 1, 8, 3),
                      (7, 31*MS, 32*MS, 0, 0, 9, 3), (7, 49*MS, 51*MS, 0, 0, 10, 3)]

    def test_real_only(self):
        row, = frames(self.e)
        self.assertEqual(row["poll_to_enqueue_ms"], 4)
        self.assertEqual(row["poll_to_real_present_ms"], 25)
        self.assertEqual(row["generated_to_real_ms"], 16)
        self.assertEqual(row["fg_gpu_ms"], 2)
        self.assertIsNone(row["enqueue_to_gpu_start_ms"])
        self.assertEqual(row["unretired_tick_upper_bound"], 2)
        self.assertEqual(next(frames(self.e, 1))["poll_to_real_present_ms"], 29)
        self.assertIsNone(next(frames(self.e, 3))["poll_ns"])

    def test_calibrated_gpu(self):
        e = self.e
        e[5] = [(6, 4, 4, 12*MS, 13*MS, 0, 2)]
        e[9] = [(t, t + 200, t // 10, 100_000_000, 1, 0, 0)
                for t in (MS, 50*MS, 100*MS, 150*MS)]
        e[6] = [(6, 15, 14*MS, 0, 3, 0, 0)]
        e[7] = [(0, 15, 15*MS, 16*MS, 1, 5, 0)]
        e[8] = [(6, 27*MS, 17*MS // 10, 25*MS // 10, 0, 8, 1)]
        row, = frames(e)
        self.assertAlmostEqual(row["enqueue_to_gpu_start_ms"], 7, places=3)
        self.assertAlmostEqual(row["gpu_end_after_enqueue_ms"], 15, places=3)
        self.assertGreater(row["gpu_end_uncertainty_width_ms"], 0)

    def test_ambiguous_or_missing(self):
        self.e[BOUNDARY].append((7, 9))
        self.assertFalse(list(frames(self.e)))
        self.e[BOUNDARY] = []
        self.assertFalse(list(frames(self.e)))
