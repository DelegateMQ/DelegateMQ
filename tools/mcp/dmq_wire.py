"""
Module: dmq_wire.py
Description:
    Decoders for the diagnostic packets DelegateMQ's reporters send over UDP,
    the same ones dmq-spy, dmq-monitor and dmq-thread read:

      SpyReporter / SpyBridge   -> SpyPacket          (remote ID 0xFFFE, default port 9999)
      NodeReporter / NodeBridge -> NodeInfoPacket     (0xFFFD, default port 9998)
                                   NodeHealthPacket   (0xFFFC)
                                   ThreadStatsPacket  (0xFFFB)

    Each datagram is one DelegateMQ message: a 10-byte DmqHeader
    (port/transport/common/DmqHeader.h, big-endian) and a payload written with
    msg_serialize (port/serialize/serialize/msg_serialize.h, little-endian):
    a string is type 8, u16 length, bytes; a number is type 1 and its bytes;
    an object (serialize::I) is type 31 and a u16 size that counts itself.

    Field order follows extras/databus/SpyPacket.h, NodePackets.h and
    extras/util/ThreadMonitorSer.h: a change there needs the same change here.

    No dependencies beyond the standard library.
"""

from __future__ import annotations

import struct
from dataclasses import dataclass, field

MARKER = 0xAA55
VERSION = 1
HEADER_SIZE = 10

SPY_REMOTE_ID = 0xFFFE
NODE_INFO_REMOTE_ID = 0xFFFD
NODE_HEALTH_REMOTE_ID = 0xFFFC
THREAD_STATS_REMOTE_ID = 0xFFFB

_T_LITERAL = 1
_T_STRING = 8
_T_USER_DEFINED = 31

STACK_UNKNOWN = 0xFFFFFFFF   # dmq::STACK_UNKNOWN

# NodeHealthPacket::sources bits
SRC_DATABUS = 1 << 0
SRC_TRANSPORT = 1 << 1
SRC_RETRY = 1 << 2
SRC_ALLOCATOR = 1 << 3


class DecodeError(ValueError):
    """The datagram isn't a valid DelegateMQ diagnostic packet."""


@dataclass
class Header:
    node_id: int
    remote_id: int
    seq: int
    length: int


def unframe(data: bytes) -> tuple[Header, bytes]:
    """Split a datagram into its DmqHeader and payload (tools/net/DmqFrame.h)."""
    if len(data) < HEADER_SIZE:
        raise DecodeError("shorter than a message header")
    marker, node_id, version, remote_id, seq, length = struct.unpack(">HBBHHH", data[:HEADER_SIZE])
    if marker != MARKER:
        raise DecodeError(f"bad marker 0x{marker:04X}")
    if version != VERSION:
        raise DecodeError(f"unsupported version {version}")
    # One message per datagram, exactly (WIRE-PROTOCOL.md section 2): a node
    # drops a datagram with bytes past the payload, so the tools do too
    if length != len(data) - HEADER_SIZE:
        raise DecodeError(f"payload length {length} where the datagram holds {len(data) - HEADER_SIZE}")
    return Header(node_id, remote_id, seq, length), data[HEADER_SIZE:]


class Reader:
    """Reads msg_serialize values in order."""

    def __init__(self, data: bytes):
        self._data = data
        self._pos = 0
        self._end = len(data)       # the open object's end, else the payload's

    def remaining(self) -> int:
        """Bytes left in the open object (or the payload, outside one)."""
        return self._end - self._pos

    def _take(self, n: int) -> bytes:
        if self._pos + n > self._end:
            raise DecodeError("object ended early" if self._end < len(self._data) else "payload ended early")
        b = self._data[self._pos:self._pos + n]
        self._pos += n
        return b

    def _type(self, expected: int) -> None:
        t = self._take(1)[0]
        if t != expected:
            raise DecodeError(f"type {t} where {expected} was expected")

    def string(self) -> str:
        self._type(_T_STRING)
        (n,) = struct.unpack("<H", self._take(2))
        return self._take(n).decode("utf-8", errors="replace")

    def _literal(self, fmt: str):
        self._type(_T_LITERAL)
        return struct.unpack(fmt, self._take(struct.calcsize(fmt)))[0]

    def u32(self) -> int:
        return self._literal("<I")

    def u64(self) -> int:
        return self._literal("<Q")

    def f32(self) -> float:
        return self._literal("<f")

    def begin_object(self) -> None:
        """Enter a serialize::I object: its type and size (the size counts its
        own 2 bytes). Reads stop at the object's end, as in msg_serialize."""
        self._type(_T_USER_DEFINED)
        (size,) = struct.unpack("<H", self._take(2))
        if size < 2 or size - 2 > self.remaining():
            raise DecodeError("object size past the payload's end")
        self._end = self._pos + size - 2

    def end_object(self) -> None:
        """Leave the object, skipping fields a newer sender added."""
        self._pos = self._end
        self._end = len(self._data)


@dataclass
class SpyPacket:
    topic: str
    value: str
    timestamp_us: int
    node: str


@dataclass
class NodeInfo:
    node: str
    hostname: str
    ip: str
    uptime_ms: int
    total_msg_count: int
    topics: list[str] = field(default_factory=list)
    omitted: int = 0    # topics the node left out of a long list ("...+N")


@dataclass
class NodeHealth:
    node: str
    ip: str
    sources: int
    databus_errors: int
    send_timeouts: int
    delivery_failures: int
    cap_exceeded: int
    pending_exceeded: int
    last_event: str
    pool_block_size: int = 0
    pool_peak: int = 0
    pool_capacity: int = 0
    pool_peak_bytes: int = 0


@dataclass
class ThreadStats:
    cpu: str
    thread: str
    queue_depth: int
    queue_depth_max_window: int
    queue_depth_max_all: int
    queue_size_limit: int
    latency_avg_ms: float
    latency_max_window_ms: float
    latency_max_all_ms: float
    invoke_avg_ms: float
    invoke_max_window_ms: float
    invoke_max_all_ms: float
    dispatch_count: int
    stack_size: int
    stack_free_min: int


def decode_spy(payload: bytes) -> SpyPacket:
    r = Reader(payload)
    r.begin_object()
    p = SpyPacket(topic=r.string(), value=r.string(), timestamp_us=r.u64(), node=r.string())
    r.end_object()
    return p


def _split_topics(text: str) -> tuple[list[str], int]:
    """NodeReporter's "a;b;...+N" list: the topics, and N left out."""
    topics = [t for t in text.split(";") if t]
    if topics and topics[-1].startswith("...+") and topics[-1][4:].isdigit():
        return topics[:-1], int(topics[-1][4:])
    return topics, 0


def decode_node_info(payload: bytes) -> NodeInfo:
    r = Reader(payload)
    r.begin_object()
    node, host, ip = r.string(), r.string(), r.string()
    uptime, total = r.u64(), r.u32()
    topics, omitted = _split_topics(r.string())
    r.end_object()
    return NodeInfo(node, host, ip, uptime, total, topics, omitted)


def decode_node_health(payload: bytes) -> NodeHealth:
    r = Reader(payload)
    r.begin_object()
    h = NodeHealth(node=r.string(), ip=r.string(), sources=r.u32(), databus_errors=r.u32(),
                   send_timeouts=r.u32(), delivery_failures=r.u32(), cap_exceeded=r.u32(),
                   pending_exceeded=r.u32(), last_event=r.string())
    # A node built before the pool fields sends none (NodeHealthPacket::read())
    if r.remaining() > 0:
        h.pool_block_size, h.pool_peak, h.pool_capacity, h.pool_peak_bytes = r.u32(), r.u32(), r.u32(), r.u32()
    r.end_object()
    return h


def decode_thread_stats(payload: bytes) -> ThreadStats:
    # ThreadStatsPacketSerializer writes the fields directly, with no object wrapper
    r = Reader(payload)
    return ThreadStats(
        cpu=r.string(), thread=r.string(),
        queue_depth=r.u32(), queue_depth_max_window=r.u32(), queue_depth_max_all=r.u32(), queue_size_limit=r.u32(),
        latency_avg_ms=r.f32(), latency_max_window_ms=r.f32(), latency_max_all_ms=r.f32(),
        invoke_avg_ms=r.f32(), invoke_max_window_ms=r.f32(), invoke_max_all_ms=r.f32(),
        dispatch_count=r.u64(), stack_size=r.u32(), stack_free_min=r.u32())


DECODERS = {
    SPY_REMOTE_ID: decode_spy,
    NODE_INFO_REMOTE_ID: decode_node_info,
    NODE_HEALTH_REMOTE_ID: decode_node_health,
    THREAD_STATS_REMOTE_ID: decode_thread_stats,
}


def decode(data: bytes):
    """Decode one datagram. Returns (Header, packet) or raises DecodeError
    (also for a valid message that isn't a diagnostic packet)."""
    header, payload = unframe(data)
    decoder = DECODERS.get(header.remote_id)
    if decoder is None:
        raise DecodeError(f"remote ID 0x{header.remote_id:04X} isn't a diagnostic packet")
    return header, decoder(payload)
