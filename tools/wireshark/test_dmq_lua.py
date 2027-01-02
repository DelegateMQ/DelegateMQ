#!/usr/bin/env python3
"""Tests for dmq.lua: builds small captures and checks what tshark decodes.

Needs tshark (installed with Wireshark) on PATH or in its default Windows
folder; the tests are skipped without it. Standard library only:

    python tools/wireshark/test_dmq_lua.py
"""

import json
import os
import shutil
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = 5555         # set as the dissector's UDP and TCP port preference
OTHER_PORT = 6666   # no preference: the UDP heuristic only
ACK = 0


def find_tshark():
    path = shutil.which("tshark")
    if path:
        return path
    path = os.path.join(os.environ.get("ProgramFiles", ""), "Wireshark", "tshark.exe")
    return path if os.path.isfile(path) else None


TSHARK = find_tshark()


def msg(remote_id, seq, payload=b"", node=2, version=1, marker=0xAA55, length=None):
    if length is None:
        length = len(payload)
    return struct.pack(">HBBHHH", marker, node, version, remote_id, seq, length) + payload


def ipv4(proto, body):
    return struct.pack(">BBHHHBBH4s4s", 0x45, 0, 20 + len(body), 1, 0, 64, proto, 0,
                       bytes([10, 0, 0, 1]), bytes([10, 0, 0, 2])) + body


def udp(data, port=PORT):
    return ipv4(17, struct.pack(">HHHH", 40000, port, 8 + len(data), 0) + data)


def tcp(*segments):
    """One packet per segment, consecutive in one TCP stream with no handshake
    (as in a capture started after the connection was made)."""
    packets, seq = [], 1000
    for data in segments:
        packets.append(ipv4(6, struct.pack(">HHIIBBHHH", 40000, PORT, seq, 1,
                                           5 << 4, 0x18, 8192, 0, 0) + data))
        seq += len(data)
    return packets


class Frame:
    def __init__(self, layers):
        def get(name):
            return layers.get(name.replace(".", "_"), layers.get(name, []))
        self.ids = [int(v, 0) for v in get("dmq.id")]
        self.seqs = [int(v) for v in get("dmq.seq")]
        self.topics = get("dmq.topic")
        self.payloads = [v.replace(":", "") for v in get("dmq.payload")]
        self.info = "".join(get("_ws.col.info") or get("_ws.col.Info"))
        self.experts = {e for e in EXPERTS if get(e)}


EXPERTS = ["dmq.bad_marker", "dmq.bad_version", "dmq.truncated", "dmq.trailing",
           "dmq.ack_payload", "dmq.short"]


def run_tshark(packets, args, snaplen=None):
    with tempfile.TemporaryDirectory() as tmp:
        pcap = os.path.join(tmp, "test.pcap")
        with open(pcap, "wb") as f:
            f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, snaplen or 65535, 101))
            for i, p in enumerate(packets):
                kept = p[:snaplen] if snaplen else p
                f.write(struct.pack("<IIII", 1, i, len(kept), len(p)) + kept)
        # A private profile: a dmq.lua already in the user's plugins folder
        # would register the protocol twice.
        env = dict(os.environ, WIRESHARK_CONFIG_DIR=tmp, HOME=tmp, APPDATA=tmp)
        cmd = [TSHARK, "-r", pcap, "-n", "-X", "lua_script:" + os.path.join(HERE, "dmq.lua"),
               "-o", "dmq.udp_ports:%d" % PORT, "-o", "dmq.tcp_ports:%d" % PORT] + args
        r = subprocess.run(cmd, env=env, capture_output=True, text=True,
                           encoding="utf-8", timeout=60)
    if r.returncode != 0 or "Lua" in r.stderr:
        raise AssertionError("tshark failed: " + r.stderr)
    return r.stdout


def decode(packets, snaplen=None, options=()):
    """A Frame per packet, as `tshark -T ek` prints it."""
    args = ["-T", "ek"]
    for field in ["dmq.id", "dmq.seq", "dmq.topic", "dmq.payload", "_ws.col.info"] + EXPERTS:
        # An expert field this dmq.lua doesn't have is an error to tshark
        if field == "dmq.short" and not HAS_SHORT:
            continue
        args += ["-e", field]
    out = run_tshark(packets, args + list(options), snaplen)
    frames = [Frame(json.loads(line)["layers"])
              for line in out.splitlines() if '"layers"' in line]
    assert len(frames) == len(packets), out
    return frames


with open(os.path.join(HERE, "dmq.lua"), encoding="utf-8") as _f:
    HAS_SHORT = '"dmq.short"' in _f.read()


@unittest.skipUnless(TSHARK, "tshark not found")
class UdpTest(unittest.TestCase):
    def test_message_and_ack(self):
        for port in (PORT, OTHER_PORT):
            data, ack = decode([udp(msg(103, 42, b"\x01\x02"), port), udp(msg(ACK, 42), port)])
            self.assertEqual((data.ids, data.seqs, data.payloads), ([103], [42], ["0102"]))
            self.assertEqual(data.info, "node=2 ID=103 seq=42 len=2")
            self.assertEqual(ack.info, "ACK node=2 seq=42")
            self.assertEqual(data.experts | ack.experts, set())

    def test_malformed(self):
        frames = decode([
            udp(msg(1, 1, b"abc", length=9)),
            udp(msg(1, 2, b"abc", length=1)),
            udp(msg(1, 3, version=2)),
            udp(msg(1, 4, marker=0x1234)),
            udp(msg(ACK, 5, b"x")),
            udp(msg(1, 6)[:7]),
        ])
        self.assertEqual([f.experts for f in frames], [
            {"dmq.truncated"}, {"dmq.trailing"}, {"dmq.bad_version"}, {"dmq.bad_marker"},
            {"dmq.ack_payload"}, {"dmq.short"}])

    def test_trailing_is_inside_the_message(self):
        text = run_tshark([udp(msg(1, 2, b"abc", length=1))], ["-V"])
        line = next(l for l in text.splitlines() if "2 extra bytes" in l)
        self.assertTrue(line.startswith("    "), text)

    def test_heuristic(self):
        bad_length, other_version, other = decode([
            udp(msg(1, 1, b"abc", length=2), OTHER_PORT),
            udp(msg(1, 2, version=2), OTHER_PORT + 1),
            udp(b"\x00" * 20, OTHER_PORT + 2)])
        self.assertEqual(bad_length.ids + other.ids, [])
        self.assertEqual(other_version.experts, {"dmq.bad_version"})

    def test_snaplen(self):
        """A packet the capture cut short isn't malformed."""
        for port in (PORT, OTHER_PORT):
            f, = decode([udp(msg(7, 1, b"\x11" * 100), port)], snaplen=20 + 8 + 10 + 4)
            self.assertEqual((f.ids, f.payloads, f.experts), ([7], ["11111111"], set()))

    def test_snaplen_in_header(self):
        f, = decode([udp(msg(7, 1, b"\x11" * 100))], snaplen=20 + 8 + 6)
        self.assertEqual((f.ids, f.experts), ([], set()))

    def test_reserved_ids(self):
        frames = decode([udp(msg(i, 1)) for i in range(0xFFFA, 0xFFFF)])
        self.assertTrue(all(len(f.topics) == 1 for f in frames), [f.topics for f in frames])
        self.assertIn("ID=0xFFFA", frames[0].info)
        text = run_tshark([udp(msg(103, 1))], ["-V"])
        self.assertIn("Remote ID: 103 (0x0067)", text)


@unittest.skipUnless(TSHARK, "tshark not found")
class TcpTest(unittest.TestCase):
    def ids(self, frames):
        return [i for f in frames for i in f.ids]

    def test_stream(self):
        a, b, c = msg(1, 1, b"a" * 30), msg(2, 2, b"b" * 30), msg(3, 3, b"c" * 30)
        stream = a + b + c
        for cuts in ([], [40], [5], [45], [41, 43, 79], list(range(1, len(stream)))):
            edges = [0] + cuts + [len(stream)]
            frames = decode(tcp(*[stream[x:y] for x, y in zip(edges, edges[1:])]))
            self.assertEqual(self.ids(frames), [1, 2, 3], cuts)
            self.assertEqual(set().union(*[f.experts for f in frames]), set(), cuts)

    def test_info_lists_every_message(self):
        """One segment ends a message, carries one and starts another: tshark
        calls the dissector more than once for it."""
        a, b, c = msg(1, 1, b"a" * 30), msg(2, 2, b"b" * 30), msg(3, 3, b"c" * 30)
        s = a + b + c
        frames = decode(tcp(s[:20], s[20:90], s[90:]))
        self.assertIn("[PSH, ACK]", frames[0].info)     # TCP's own text, not blanked
        self.assertEqual(frames[1].info, "node=2 ID=1 seq=1 len=30 | node=2 ID=2 seq=2 len=30")
        self.assertEqual(frames[2].info, "node=2 ID=3 seq=3 len=30")

    def test_capture_started_mid_stream(self):
        """The tail of a message is skipped; what follows is decoded."""
        tail = b"\xff" * 25
        for first in ([tail + msg(1, 1, b"a")], [tail, msg(1, 1, b"a")],
                      [b"\xff" * 3 + msg(1, 1, b"a")], [b"\xff" * 3, msg(1, 1, b"a")],
                      [tail + msg(1, 1, b"a")[:3], msg(1, 1, b"a")[3:]],
                      [tail + b"\xaa", b"\xff" * 20 + msg(1, 1, b"a")]):
            frames = decode(tcp(*first, msg(2, 2, b"b"), msg(ACK, 1)))
            self.assertEqual(self.ids(frames), [1, 2, ACK], first)
            self.assertEqual(set().union(*[f.experts for f in frames]), {"dmq.bad_marker"})

    def test_marker_in_skipped_payload(self):
        """0xAA55 alone in the payload isn't taken for a header."""
        frames = decode(tcp(b"\xff\xaa\x55\xff\xff" + b"\xff" * 20 + msg(1, 1, b"a")))
        self.assertEqual(self.ids(frames), [1])

    def test_large_message(self):
        big = msg(9, 1, b"z" * 65535)
        parts = [big[i:i + 1400] for i in range(0, len(big), 1400)]
        frames = decode(tcp(*parts, msg(2, 2)))
        self.assertEqual(self.ids(frames), [9, 2])
        self.assertEqual(len(frames[-2].payloads[0]), 2 * 65535)

    def test_without_reassembly(self):
        a = msg(1, 1, b"a" * 30)
        for options, snaplen in ((["-o", "tcp.desegment_tcp_streams:FALSE"], None), ([], 60)):
            packets = tcp(a[:25], a[25:] + msg(2, 2)) if options else tcp(a, msg(2, 2))
            frames = decode(packets, snaplen, options)
            self.assertEqual(self.ids(frames), [1, 2])
            self.assertNotIn("dmq.truncated", frames[0].experts)

    def test_bad_version(self):
        frames = decode(tcp(msg(1, 1, b"ab", version=2) + msg(2, 2)))
        self.assertEqual((self.ids(frames), frames[0].experts), ([1, 2], {"dmq.bad_version"}))


if __name__ == "__main__":
    unittest.main()
