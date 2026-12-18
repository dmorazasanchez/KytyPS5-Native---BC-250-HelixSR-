"""No socket or service access. Simulate replies and interrupted shutdown."""
import importlib.util
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location("decky", Path(__file__).parents[1] / "kytyps5-decky.py")
d = importlib.util.module_from_spec(spec)
spec.loader.exec_module(d)


class DeckyTests(unittest.IsolatedAsyncioTestCase):
    async def test_reply_order_and_disconnect(self):
        class Fake:
            sent = []
            replies = iter([dict(type=d.REPLY, id=90),
                            dict(type=d.ERROR, id=3, error="busy"),
                            dict(type=d.REPLY, id=1, result="ok")])

            async def send_json(self, msg):
                self.sent.append(msg)

            async def receive_json(self):
                msg = next(self.replies, None)
                if not msg:
                    raise ConnectionError("lost")
                return msg

        client = d.Decky()
        client.ws = Fake()
        client.next_id = 0
        results = await client.call_each("test", [("a",), ("b",), ("c",)])
        self.assertEqual(results[0], "ok")
        self.assertIsInstance(results[1], ConnectionError)
        self.assertIsInstance(results[2], RuntimeError)
        self.assertEqual([m["id"] for m in client.ws.sent if m["type"] == d.RECEIVED], [3, 1])

    async def test_recovery_before_disable(self):
        batches = []

        class Fake:
            async def __aenter__(self):
                return self

            async def __aexit__(self, *exc):
                pass

            async def call(self, route, *args):
                if route == "loader/get_plugins":
                    return [{"name": n} for n in ("a", "b", "off", "KytyPS5-Native")]
                return ["off"] if route == "utilities/settings/get" else None

            async def call_each(self, route, calls, done):
                batches.append((calls, d.read_state()))

        with tempfile.TemporaryDirectory() as tmp, patch.multiple(
                d, Decky=Fake, SHARE=tmp, STATE=tmp+"/state", KEEP=tmp+"/keep"):
            for parallel in ("0", "1", ""):
                batches.clear()
                d.write_state([])
                with patch.dict(os.environ, KYTY_DECKY_PARALLEL_DISABLE=parallel):
                    await d.disable()
                expected = [([("a",), ("b",)], ["a", "b"])] if parallel != "0" else [
                    ([("a",)], ["a"]), ([("b",)], ["a", "b"])]
                self.assertEqual(batches, expected)
                await d.enable()
                self.assertEqual(d.read_state(), [])


if __name__ == "__main__":
    unittest.main()
