"""
Tests for dmq_wire.py (packets built byte by byte the way msg_serialize and
DmqHeader write them) and dmq_mqtt.parse_broker(). Standard library only.

Usage:
    python tools/mcp/test_dmq_wire.py
"""

import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import dmq_wire as w  # noqa: E402
import dmq_mqtt  # noqa: E402  (paho-mqtt is imported only when a link is made)


def s(text: str) -> bytes:
    b = text.encode()
    return bytes([8]) + struct.pack("<H", len(b)) + b


def lit(fmt: str, v) -> bytes:
    return bytes([1]) + struct.pack(fmt, v)


def obj(body: bytes) -> bytes:
    return bytes([31]) + struct.pack("<H", len(body) + 2) + body


def frame(remote_id: int, payload: bytes, version: int = 1, marker: int = 0xAA55) -> bytes:
    return struct.pack(">HBBHHH", marker, 0, version, remote_id, 7, len(payload)) + payload


class WireTests(unittest.TestCase):
    def test_spy(self):
        body = s("sensor/temp") + s("21 C") + lit("<Q", 123456) + s("NodeA")
        h, p = w.decode(frame(w.SPY_REMOTE_ID, obj(body)))
        self.assertEqual(h.seq, 7)
        self.assertEqual((p.topic, p.value, p.timestamp_us, p.node), ("sensor/temp", "21 C", 123456, "NodeA"))

    def test_node_info(self):
        body = s("N") + s("host") + s("10.0.0.2") + lit("<Q", 5000) + lit("<I", 42) + s("a;b;")
        _, p = w.decode(frame(w.NODE_INFO_REMOTE_ID, obj(body)))
        self.assertEqual(p.topics, ["a", "b"])
        self.assertEqual(p.total_msg_count, 42)

    def test_node_health_without_and_with_pool_fields(self):
        base = s("N") + s("ip") + b"".join(lit("<I", v) for v in (1, 2, 3, 4, 5, 6)) + s("last")
        _, old = w.decode(frame(w.NODE_HEALTH_REMOTE_ID, obj(base)))
        self.assertEqual((old.delivery_failures, old.pool_capacity), (4, 0))
        pool = b"".join(lit("<I", v) for v in (64, 9, 10, 640))
        _, new = w.decode(frame(w.NODE_HEALTH_REMOTE_ID, obj(base + pool)))
        self.assertEqual((new.pool_peak, new.pool_capacity), (9, 10))

    def test_thread_stats(self):
        body = (s("cpu") + s("worker") + b"".join(lit("<I", v) for v in (1, 2, 3, 100))
                + b"".join(lit("<f", v) for v in (0.5, 1.0, 2.0, 0.25, 0.5, 4.0))
                + lit("<Q", 99) + lit("<I", 4096) + lit("<I", 512))
        _, p = w.decode(frame(w.THREAD_STATS_REMOTE_ID, body))
        self.assertEqual((p.thread, p.queue_size_limit, p.dispatch_count, p.stack_free_min), ("worker", 100, 99, 512))
        self.assertAlmostEqual(p.invoke_max_all_ms, 4.0)

    def test_rejects(self):
        good = obj(s("t") + s("v") + lit("<Q", 1) + s("n"))
        for bad in (b"\x00" * 5,                                  # short
                    frame(w.SPY_REMOTE_ID, good, version=2),      # version
                    frame(w.SPY_REMOTE_ID, good, marker=0x1234),  # marker
                    frame(w.SPY_REMOTE_ID, good)[:-1],            # payload cut
                    frame(0x0042, good),                          # not a diagnostic ID
                    frame(w.SPY_REMOTE_ID, obj(s("t") + lit("<Q", 1))),   # wrong type
                    frame(w.SPY_REMOTE_ID, good) + b"\x00",       # bytes past the payload: a node drops it
                    # an object whose size ends before its last field
                    frame(w.SPY_REMOTE_ID, bytes([31]) + struct.pack("<H", len(good) - 3 - 1) + good[3:])):
            with self.assertRaises(w.DecodeError):
                w.decode(bad)

    def test_node_info_omitted_topics(self):
        head = s("N") + s("host") + s("ip") + lit("<Q", 1) + lit("<I", 2)
        _, p = w.decode(frame(w.NODE_INFO_REMOTE_ID, obj(head + s("a;b;...+12"))))
        self.assertEqual((p.topics, p.omitted), (["a", "b"], 12))
        _, p = w.decode(frame(w.NODE_INFO_REMOTE_ID, obj(head + s("...+3"))))    # none fit
        self.assertEqual((p.topics, p.omitted), ([], 3))
        _, p = w.decode(frame(w.NODE_INFO_REMOTE_ID, obj(head + s("a;...+x"))))  # not a count
        self.assertEqual((p.topics, p.omitted), (["a", "...+x"], 0))

    def test_object_bounds(self):
        # A newer sender's extra field is skipped, as msg_serialize does
        body = s("t") + s("v") + lit("<Q", 1) + s("n") + lit("<I", 77)
        _, p = w.decode(frame(w.SPY_REMOTE_ID, obj(body)))
        self.assertEqual(p.node, "n")
        # NodeHealth's optional pool fields are read only inside the object:
        # bytes after it (in the same payload) aren't taken for them
        base = s("N") + s("ip") + b"".join(lit("<I", v) for v in (1, 2, 3, 4, 5, 6)) + s("last")
        pool = b"".join(lit("<I", v) for v in (64, 9, 10, 640))
        _, h = w.decode(frame(w.NODE_HEALTH_REMOTE_ID, obj(base) + pool))
        self.assertEqual(h.pool_capacity, 0)


class BrokerUriTests(unittest.TestCase):
    def test_forms(self):
        for uri, want in (("tcp://10.0.0.5:1884", ("10.0.0.5", 1884)), ("mqtt://broker", ("broker", 1883)),
                          ("localhost:1999", ("localhost", 1999)), ("localhost", ("localhost", 1883))):
            self.assertEqual(dmq_mqtt.parse_broker(uri), want)

    def test_rejects(self):
        for uri in ("ssl://h:8883", "ws://h", "tcp://"):
            with self.assertRaises(ValueError):
                dmq_mqtt.parse_broker(uri)


if __name__ == "__main__":
    unittest.main()
