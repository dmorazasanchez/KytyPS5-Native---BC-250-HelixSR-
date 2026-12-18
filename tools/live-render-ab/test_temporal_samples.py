"""Small, GPU-free checks of the temporal readback evidence."""
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

import temporal_samples as ts


class TemporalTests(unittest.TestCase):
    def test_duplicates_are_not_evidence(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "events"
            p.write_text('{"event":"temporal_done","id":9}\n' * 2)
            with self.assertRaises(ValueError):
                ts.load_replies(p)

    def test_period_and_gap(self):
        rows = [dict(id=i, source=i + (i >= 38), jitter=[i % 32, 0], mask=0, filtered=1, pre=1,
                     flags=88, mv=[1, 1], backend=1, render=[1920, 1080], output=[3840, 2160],
                     ok=i != 55, early_guides=1, reset=0, predicted=0, reused=0,
                     early_release=0, ms=33, gpu_ms=3, rt_ms=4) for i in range(96)]
        report = ts.summary(rows)
        self.assertEqual((report["period"], report["distinct"], report["ok"], report["gaps"]), (32, 32, 95, 1))
        rows[39]["jitter"] = [0, 0]
        self.assertIsNone(ts.summary(rows)["period"])

    def test_moving_ramp(self):
        with patch.object(ts, "WIDTH", 64), patch.object(ts, "HEIGHT", 64):
            prev = [x / 20 + y / 30 for y in range(64) for x in range(64)]
            cur = [v + 1.5 / 20 + .75 / 30 for v in prev]
            mv = struct.pack("<ee", 2, .5) * len(prev)
            result = ts.errors(prev, cur, mv, -.5, .25)
            self.assertGreater(result["points"], 0)
            self.assertAlmostEqual(result["as_sent"], 0)
            self.assertGreater(result["zero_motion"], result["no_jitter"])
            self.assertGreater(result["flip_jitter"], result["no_jitter"])
            self.assertGreater(result["reverse_motion"], result["zero_motion"])

    def test_gpu_timestamp_sampling(self):
        rows = [
            dict(id=i, source=i, jitter=[i % 4, 0], mask=0, filtered=1, pre=1,
                 flags=88, mv=[1, 1], backend=1, render=[1920, 1080], output=[3840, 2160],
                 ok=i != 3, early_guides=1, reset=0, predicted=0, reused=0,
                 early_release=1, ms=25.0, rt_ms=4.0,
                 gpu_ms=3.0 if i in (0, 2) else 99.0,
                 gpu_total_ms=3.5 if i in (0, 2) else 99.0,
                 gpu_sample=1 if i in (0, 2, 3) else 0,
                 live_cam=1 if i > 0 else 0,
                 camera=[1e30, 0.15, 0.317 + i * 0.01])
            for i in range(8)
        ]
        report = ts.summary(rows)
        self.assertEqual(report["timestamp_samples"], 2)
        self.assertEqual(report["gpu_ms"], dict(mean=3.0, p99=3.0))
        self.assertEqual(report["gpu_total_ms"], dict(mean=3.5, p99=3.5))
        self.assertEqual(report["live_cam"], 7)
        self.assertEqual(report["camera"]["far"], [0.15, 0.15])
        self.assertEqual(report["camera"]["fov_y"], [0.317, 0.387])


if __name__ == "__main__":
    unittest.main()
