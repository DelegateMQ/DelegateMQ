"""
Module: dmq_mcp.py
Description:
    MCP server that lets a coding agent observe a running DelegateMQ system:
    DataBus traffic, nodes and their health, thread queues and latency, and
    log lines. It listens for the same UDP packets as dmq-spy, dmq-monitor
    and dmq-thread (SpyReporter/SpyBridge, NodeReporter/NodeBridge), so the
    application needs nothing new: if those consoles can see it, so can this.

    Read-only by default: it never sends anything to the application.

    With --mqtt-broker it also reads the JSON topics an application's
    MqttBridge exposes (mqtt_state). With --allow-commands as well, it can
    drive the system: send_command publishes a command to a topic the
    application accepts with JsonTopics::Accept<T>() and returns what changed.
    The application decides which topics can be commanded and validates every
    payload in its fromJson; --command-topics narrows that further.

    Runs over stdio. Install it from PyPI (package dmq-mcp) and register it
    with an MCP client, e.g. Claude Code:
        claude mcp add delegatemq -- uvx dmq-mcp
    or, from a clone of the repository:
        claude mcp add delegatemq -- python tools/mcp/dmq_mcp.py
    See tools/mcp/README.md for options (ports, multicast, MQTT) and the tools.

Usage:
    dmq-mcp (or python tools/mcp/dmq_mcp.py) [--spy-port 9999] [--node-port 9998]
                                [--bind 0.0.0.0] [--multicast-group 239.0.0.1 --interface 192.168.0.10]
                                [--mqtt-broker tcp://127.0.0.1:1883 --mqtt-prefix thermo]
                                [--allow-commands [--command-topics "thermostat/*,pump/cmd"]]
"""

from __future__ import annotations

__version__ = "1.0.0"   # the dmq-mcp package's own version, not the library's

import argparse
import asyncio
import collections
import fnmatch
import json
import socket
import struct
import sys
import threading
import time
from dataclasses import asdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import dmq_wire as wire  # noqa: E402

try:   # mcp 2.x
    from mcp.server.mcpserver import MCPServer  # noqa: E402
except ImportError:   # mcp 1.x
    from mcp.server.fastmcp import FastMCP as MCPServer  # noqa: E402
from mcp.types import ToolAnnotations  # noqa: E402

HISTORY_PER_TOPIC = 50       # values kept per topic for read_topic()
TRAFFIC_RING = 5000          # recent DataBus messages kept for sample_traffic()/search
LOG_RING = 1000              # recent log lines (topics "log/<level>/<tag>")
LOG_LEVELS = {"ERR": 1, "WRN": 2, "INF": 3, "DBG": 4}


# NodeHealth counters, totals since the node booted
HEALTH_COUNTERS = ("databus_errors", "send_timeouts", "delivery_failures", "cap_exceeded", "pending_exceeded")


class Store:
    """Everything received so far, updated by the listener threads."""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.started = time.time()
        self.datagrams = 0
        self.decode_errors = 0
        self.last_decode_error = ""
        self.topics: dict[tuple, dict] = {}   # key: (topic, name@ip): nodes can publish the same topic
        self.traffic: collections.deque = collections.deque(maxlen=TRAFFIC_RING)
        self.logs: collections.deque = collections.deque(maxlen=LOG_RING)
        self.nodes: dict[str, dict] = {}      # key: node name + ip
        self.threads: dict[tuple, dict] = {}  # key: (sender IP, cpu, thread): node names can repeat
        self.seq = 0                          # increments per DataBus message

    def add(self, header: wire.Header, packet, src: str) -> None:
        now = time.time()
        with self.lock:
            self.datagrams += 1
            if isinstance(packet, wire.SpyPacket):
                self._add_spy(packet, now, src)
            elif isinstance(packet, wire.NodeInfo):
                n = self._node(packet.node, packet.ip, now, src)
                n["info"] = asdict(packet)
            elif isinstance(packet, wire.NodeHealth):
                n = self._node(packet.node, packet.ip, now, src)
                n["health"] = asdict(packet)
                # Counters are totals since the node booted; keep the first ones
                # seen so diagnose() can tell old problems from new ones. A counter
                # below its baseline means the node rebooted: everything since
                # then happened while watched, so the baseline becomes zero.
                base = n.get("_health_at_start")
                if base is None:
                    n["_health_at_start"] = asdict(packet)
                elif any(n["health"][k] < base[k] for k in HEALTH_COUNTERS):
                    n["_health_at_start"] = dict(base, **{k: 0 for k in HEALTH_COUNTERS})
            elif isinstance(packet, wire.ThreadStats):
                row = asdict(packet)
                row["last_seen"] = now
                row["source"] = src
                self.threads[(src, packet.cpu, packet.thread)] = row

    def _add_spy(self, p: wire.SpyPacket, now: float, src: str) -> None:
        self.seq += 1
        # name@ip, as nodes are keyed: two boards may share a node name
        msg = {"seq": self.seq, "time": now, "topic": p.topic, "value": p.value,
               "timestamp_us": p.timestamp_us, "node": f"{p.node}@{src}" if p.node else src}
        self.traffic.append(msg)
        if p.topic.startswith("log/"):
            parts = p.topic.split("/", 2)
            self.logs.append({"seq": self.seq, "time": now, "level": parts[1] if len(parts) > 1 else "",
                              "tag": parts[2] if len(parts) > 2 else "", "text": p.value,
                              "node": msg["node"]})
            return
        key = (p.topic, msg["node"])
        t = self.topics.get(key)
        if t is None:
            t = self.topics[key] = {"count": 0, "first_seen": now,
                                        "history": collections.deque(maxlen=HISTORY_PER_TOPIC)}
        t["count"] += 1
        t["history"].append(msg)

    def _node(self, name: str, ip: str, now: float, src: str) -> dict:
        key = f"{name}@{ip}"
        n = self.nodes.setdefault(key, {"node": name, "ip": ip, "source": src, "first_seen": now})
        n["last_seen"] = now
        return n

    def error(self, text: str) -> None:
        with self.lock:
            self.decode_errors += 1
            self.last_decode_error = text


STORE = Store()
LISTEN: dict = {}
MQTT = None                    # dmq_mqtt.MqttLink with --mqtt-broker


class CommandPolicy:
    """What send_command may do, set from the command line."""

    def __init__(self) -> None:
        self.allowed = False
        self.patterns: list[str] = []        # empty: every topic the application accepts
        self.per_minute = 30
        self.sent: collections.deque = collections.deque(maxlen=200)   # audit: {time, topic, payload, result}
        self.lock = threading.Lock()

    def check(self, topic: str) -> str:
        """"" if a command to `topic` may be sent now, otherwise why not."""
        if not self.allowed:
            return "commands are disabled (start the server with --allow-commands)"
        if not topic or any(c in topic for c in "#+") or topic.startswith("/") or topic.endswith("/set"):
            return f"'{topic}' isn't a topic name: give the JsonTopics::Accept() topic, without the prefix or '/set'"
        if self.patterns and not any(fnmatch.fnmatchcase(topic, p) for p in self.patterns):
            return f"'{topic}' isn't in --command-topics ({', '.join(self.patterns)})"
        with self.lock:
            now = time.time()
            if sum(1 for c in self.sent if now - c["time"] < 60) >= self.per_minute:
                return f"rate limit: {self.per_minute} commands a minute (--max-commands-per-minute)"
        return ""

    def record(self, topic: str, payload: str, result: str) -> None:
        with self.lock:
            self.sent.append({"time": time.time(), "topic": topic, "payload": payload, "result": result or "sent"})
        print(f"dmq-mcp: command {topic} {payload} -> {result or 'sent'}", file=sys.stderr, flush=True)


COMMANDS = CommandPolicy()


def listen(port: int, bind: str, group: str | None, iface: str) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    if group:
        # Several listeners may share a multicast group; unicast stays exclusive
        # so a second listener (a console already running) shows as a bind error
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        sock.bind((bind, port))
    except OSError as e:
        LISTEN[port] = f"bind failed: {e} (is dmq-spy/dmq-monitor/dmq-thread already listening?)"
        return
    if group:
        mreq = struct.pack("4s4s", socket.inet_aton(group), socket.inet_aton(iface))
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)
    LISTEN[port] = f"listening on {bind}:{port}" + (f", multicast {group} via {iface}" if group else "")
    while True:
        try:
            data, addr = sock.recvfrom(65535)
        except OSError:
            continue
        try:
            header, packet = wire.decode(data)
        except wire.DecodeError as e:
            STORE.error(f"{addr[0]}:{addr[1]}: {e}")
            continue
        STORE.add(header, packet, addr[0])


def _age(t: float) -> float:
    return round(time.time() - t, 1)


READ_ONLY = ToolAnnotations(readOnlyHint=True, openWorldHint=False)

mcp = MCPServer(
    "delegatemq",
    instructions=(
        "Observes a running DelegateMQ system through the diagnostic packets its "
        "SpyReporter/SpyBridge and NodeReporter/NodeBridge send. Start with get_status, "
        "then diagnose for a summary of problems. Data only arrives if the application "
        "starts those reporters (see tools/TOOLS.md). mqtt_state and send_command exist only "
        "when the server was started with an MQTT broker; send_command drives the real system "
        "(possibly hardware): say what you will send and why before each one, and check the "
        "result it returns."),
)


@mcp.tool(annotations=READ_ONLY)
def get_status() -> dict:
    """What the server is listening on and what it has received so far.
    Call this first: no data means the application isn't sending diagnostics
    to these ports (it needs SpyBridge/SpyReporter and NodeBridge/NodeReporter)."""
    with STORE.lock:
        status = {
            "listening": dict(LISTEN),
            "uptime_s": _age(STORE.started),
            "datagrams": STORE.datagrams,
            "decode_errors": STORE.decode_errors,
            "last_decode_error": STORE.last_decode_error,
            "topics": len({topic for topic, _ in STORE.topics}),
            "nodes": len(STORE.nodes),
            "threads": len(STORE.threads),
            "log_lines": len(STORE.logs),
        }
    if MQTT is None:
        status["mqtt"] = "off (start with --mqtt-broker to read an MqttBridge)"
    else:
        s = MQTT.state()
        status["mqtt"] = {k: s[k] for k in ("broker", "prefix", "connected", "last_error", "bridge_online")}
        status["mqtt"]["topics"] = len(s["topics"])
    with COMMANDS.lock:
        status["commands"] = ("off (read-only)" if not COMMANDS.allowed else
                              {"allowed_topics": COMMANDS.patterns or "every topic the application accepts",
                               "per_minute": COMMANDS.per_minute, "sent": len(COMMANDS.sent)})
    return status


def mqtt_state(prefix: str = "") -> dict:
    """The JSON topics the application's MqttBridge exposes (JsonTopics::Expose),
    latest value of each, and whether the bridge is online. `prefix` filters
    by topic name (without the MQTT prefix)."""
    return MQTT.state(prefix)


async def send_command(topic: str, payload: str, watch_seconds: float = 2.0) -> dict:
    """Send a command to the running system: publishes `payload` (JSON) to the
    MqttBridge command topic for `topic` ("<prefix>/<topic>/set"), which the
    application handles if it called JsonTopics::Accept<T>(topic, fromJson).
    `topic` is the DataBus topic name, e.g. "thermostat/setpoint".

    This changes the real system, possibly hardware: state what you send and
    why first. Then it watches for `watch_seconds` (at most 30) and returns
    what changed: MQTT topics, DataBus traffic, and WRN/ERR logs. Nothing
    confirms delivery to the application: a topic it didn't Accept() is
    simply ignored, and a payload its fromJson rejects is reported through
    JsonTopics::OnEvent(), which shows here only if the application logs it.
    Judge the effect from the returned changes."""
    why_not = COMMANDS.check(topic)
    if why_not:
        COMMANDS.record(topic, payload, "refused: " + why_not)
        return {"sent": False, "error": why_not}
    try:
        json.loads(payload)
    except ValueError as e:
        COMMANDS.record(topic, payload, "refused: not JSON")
        return {"sent": False, "error": f"payload isn't valid JSON ({e}); MqttBridge commands are JSON"}
    mqtt_mark = MQTT.mark()
    with STORE.lock:
        spy_mark = STORE.seq
    error = await asyncio.to_thread(MQTT.publish_command, topic, payload)
    COMMANDS.record(topic, payload, error)
    if error:
        return {"sent": False, "error": error}
    watch = max(0.0, min(watch_seconds, 30.0))
    await asyncio.sleep(watch)
    with STORE.lock:
        traffic = [{"topic": m["topic"], "value": m["value"]} for m in STORE.traffic
                   if m["seq"] > spy_mark and not m["topic"].startswith("log/")]
        new_logs = [l for l in STORE.logs if l["seq"] > spy_mark]
    return {
        "sent": True,
        "mqtt_topic": f"{MQTT.prefix}/{topic}/set",
        "watched_seconds": watch,
        "mqtt_changes": MQTT.since(mqtt_mark)[:100],
        "databus_traffic": traffic[:100],
        "warnings_and_errors": [{"level": l["level"], "tag": l["tag"], "text": l["text"]}
                                for l in new_logs if l["level"] in ("ERR", "WRN")],
    }


@mcp.tool(annotations=READ_ONLY)
def list_nodes() -> list[dict]:
    """Nodes that sent NodeReporter packets: name, host, IP, uptime, topics
    (info.omitted: topics a long list left out), and health counters (DataBus errors, ACK timeouts, delivery failures,
    cap/pending exceeded, last problem, allocator pool peak)."""
    with STORE.lock:
        out = []
        for n in STORE.nodes.values():
            row = {k: v for k, v in n.items() if k not in ("first_seen", "last_seen", "_health_at_start")}
            row["seconds_since_last_packet"] = _age(n["last_seen"])
            out.append(row)
        return out


@mcp.tool(annotations=READ_ONLY)
def list_topics(prefix: str = "") -> list[dict]:
    """DataBus topics seen by the spy (log lines excluded), one row per topic
    and sending node, with message count, approximate rate and the latest
    value. `prefix` filters by topic name."""
    with STORE.lock:
        out = []
        for (name, node), t in sorted(STORE.topics.items()):
            if not name.startswith(prefix):
                continue
            last = t["history"][-1]
            span = max(last["time"] - t["first_seen"], 1e-3)
            out.append({"topic": name, "node": node, "count": t["count"],
                        "rate_hz": round((t["count"] - 1) / span, 2) if t["count"] > 1 else None,
                        "latest_value": last["value"], "seconds_since_last": _age(last["time"])})
        return out


@mcp.tool(annotations=READ_ONLY)
def read_topic(topic: str, history: int = 10, node: str = "") -> dict:
    """The latest values of one DataBus topic, newest last (at most 50), from
    every node that publishes it or only from `node` (a node name, or
    name@ip for one board when several share the name). Values are the
    application's stringified form ("?" if it registered no stringifier)."""
    with STORE.lock:
        found = [(n, t) for (name, n), t in STORE.topics.items()
                 if name == topic and (not node or n == node or n.split("@")[0] == node)]
        if not found:
            return {"topic": topic, "error": "not seen" + (f" from node '{node}'" if node else ""),
                    "known_topics": sorted({name for name, _ in STORE.topics})[:50]}
        hist = sorted((m for _, t in found for m in t["history"]), key=lambda m: m["seq"])
        hist = hist[-max(1, min(history, HISTORY_PER_TOPIC)):]
        return {"topic": topic, "nodes": sorted(n for n, _ in found), "count": sum(t["count"] for _, t in found),
                "values": [{"value": m["value"], "node": m["node"], "timestamp_us": m["timestamp_us"],
                            "seconds_ago": _age(m["time"])} for m in hist]}


@mcp.tool(annotations=READ_ONLY)
async def sample_traffic(seconds: float = 3.0, topic_prefix: str = "", max_messages: int = 200) -> dict:
    """Watch DataBus traffic for `seconds` (at most 30) and return the messages
    that arrived, in order, optionally only topics starting with `topic_prefix`."""
    seconds = max(0.1, min(seconds, 30.0))
    with STORE.lock:
        start_seq = STORE.seq
    await asyncio.sleep(seconds)
    with STORE.lock:
        msgs = [m for m in STORE.traffic if m["seq"] > start_seq and m["topic"].startswith(topic_prefix)]
    total = len(msgs)
    return {"seconds": seconds, "messages": total, "truncated": total > max_messages,
            "traffic": [{k: m[k] for k in ("topic", "value", "node", "timestamp_us")} for m in msgs[:max_messages]]}


@mcp.tool(annotations=READ_ONLY)
def thread_table(sort_by: str = "latency_max_window_ms") -> list[dict]:
    """Per-thread statistics from ThreadMonitor (via NodeReporter): queue depth
    (now, window peak, all-time peak, limit), dispatch latency and handler
    time (avg/window max/all-time max, ms), dispatch count, stack size and
    least free stack. Sorted descending by `sort_by` (any numeric column)."""
    with STORE.lock:
        rows = []
        for r in STORE.threads.values():
            row = dict(r)
            row["seconds_since_update"] = _age(row.pop("last_seen"))
            for k in ("stack_size", "stack_free_min"):
                if row[k] == wire.STACK_UNKNOWN:
                    row[k] = None
            rows.append(row)
    key = sort_by if rows and isinstance(rows[0].get(sort_by), (int, float)) else "latency_max_window_ms"
    return sorted(rows, key=lambda r: r.get(key) or 0, reverse=True)


@mcp.tool(annotations=READ_ONLY)
def recent_logs(min_level: str = "WRN", tag: str = "", limit: int = 50) -> list[dict]:
    """Log lines the application sent through SpyLogSink (DMQ_LOG_* to topic
    "log/<level>/<tag>"), newest last. `min_level`: ERR, WRN, INF or DBG."""
    worst = LOG_LEVELS.get(min_level.upper(), 2)
    with STORE.lock:
        rows = [dict(r, seconds_ago=_age(r["time"])) for r in STORE.logs
                if LOG_LEVELS.get(r["level"], 4) <= worst and r["tag"].startswith(tag)]
    for r in rows:
        r.pop("time")
        r.pop("seq")
    return rows[-max(1, limit):]


@mcp.tool(annotations=READ_ONLY)
def diagnose() -> dict:
    """A summary of likely problems in what has been received: nodes gone
    silent or reporting health errors, queues near their limit, slow
    dispatch or handlers, low stack, a nearly full allocator pool, error
    and warning logs, and topics that stopped. Each finding names its source; health
    counters say how many happened since boot and how many while watched."""
    findings: list[dict] = []

    def add(severity: str, where: str, what: str) -> None:
        findings.append({"severity": severity, "where": where, "finding": what})

    with STORE.lock:
        if STORE.datagrams == 0:
            add("info", "server", "no diagnostic packets yet: is the application running SpyBridge/SpyReporter "
                f"or NodeBridge/NodeReporter aimed at ports {', '.join(str(p) for p in sorted(LISTEN))}?")
        for n in STORE.nodes.values():
            name = f"{n['node']}@{n['ip']}"
            if _age(n["last_seen"]) > 10:
                add("warn", name, f"no packet for {_age(n['last_seen'])} s: node stopped, hung or unreachable")
            h = n.get("health")
            if h:
                for k, label in (("databus_errors", "DataBus errors"), ("send_timeouts", "ACK timeouts (retried)"),
                                 ("delivery_failures", "delivery failures (gave up)"),
                                 ("cap_exceeded", "sends rejected: too many unacknowledged"),
                                 ("pending_exceeded", "expired entries piling up")):
                    if h[k]:
                        new = h[k] - n["_health_at_start"][k]
                        if new > 0:
                            add("error" if k in ("delivery_failures", "cap_exceeded") else "warn", name,
                                f"{h[k]} {label} since boot, {new} while watched")
                        else:
                            add("info", name, f"{h[k]} {label} since boot, none while watched")
                if h["last_event"]:
                    add("info", name, f"last problem: {h['last_event']}")
                if h["pool_capacity"] and h["pool_peak"] >= 0.9 * h["pool_capacity"]:
                    add("error", name, f"allocator pool of {h['pool_block_size']} B blocks peaked at "
                        f"{h['pool_peak']}/{h['pool_capacity']}: the next allocation past it faults")
        for r in STORE.threads.values():
            name = f"{r['cpu']}/{r['thread']}@{r['source']}"
            if r["queue_size_limit"] and r["queue_depth_max_all"] >= 0.8 * r["queue_size_limit"]:
                add("warn", name, f"queue peaked at {r['queue_depth_max_all']}/{r['queue_size_limit']}: "
                    "near its limit (FullPolicy decides what happens when full)")
            if r["latency_max_window_ms"] > 100:
                add("warn", name, f"dispatch latency up to {r['latency_max_window_ms']:.1f} ms: "
                    "the thread is busy or blocked")
            if r["invoke_max_window_ms"] > 100:
                add("warn", name, f"a handler ran {r['invoke_max_window_ms']:.1f} ms: long handlers delay the queue")
            if r["stack_size"] not in (0, wire.STACK_UNKNOWN) and r["stack_free_min"] != wire.STACK_UNKNOWN \
                    and r["stack_free_min"] < 0.1 * r["stack_size"]:
                add("error", name, f"stack nearly used up: {r['stack_free_min']} of {r['stack_size']} bytes left at worst")
        errs = [l for l in STORE.logs if l["level"] == "ERR"]
        warns = [l for l in STORE.logs if l["level"] == "WRN"]
        if errs:
            add("error", "logs", f"{len(errs)} ERR lines, latest: [{errs[-1]['tag']}] {errs[-1]['text']}")
        if warns:
            add("warn", "logs", f"{len(warns)} WRN lines, latest: [{warns[-1]['tag']}] {warns[-1]['text']}")
        for (topic, node), t in STORE.topics.items():
            name = f"{topic} from {node}"
            hist = list(t["history"])
            if len(hist) >= 5:
                gaps = [b["time"] - a["time"] for a, b in zip(hist, hist[1:])]
                period = sum(gaps) / len(gaps)
                spread = (sum((g - period) ** 2 for g in gaps) / len(gaps)) ** 0.5
                silent = _age(hist[-1]["time"])
                # Only a periodic topic (telemetry, heartbeats) is expected to keep
                # arriving; an event topic (commands, alarms) is quiet by nature
                if period > 0 and spread < 0.5 * period and silent > max(5 * period, 5):
                    add("warn", name, f"topic stopped: usually every {period:.2f} s, nothing for {silent} s")
        if MQTT is not None:
            s = MQTT.state()
            if not s["connected"]:
                add("warn", "mqtt", f"not connected to {s['broker']}: {s['last_error'] or 'connecting'}")
            elif s["bridge_online"] is False:
                add("error", "mqtt", f"MqttBridge '{s['prefix']}' is offline (its Last Will fired): "
                    "the application or its broker connection went down")
            elif s["bridge_online"] is None:
                add("info", "mqtt", f"no '{s['prefix']}/online' topic: is an MqttBridge running with that prefix?")
        if STORE.decode_errors:
            add("info", "server", f"{STORE.decode_errors} datagrams not understood, latest: {STORE.last_decode_error}")
    order = {"error": 0, "warn": 1, "info": 2}
    findings.sort(key=lambda f: order[f["severity"]])
    return {"findings": findings, "count": len(findings)}


def main() -> int:
    ap = argparse.ArgumentParser(prog="dmq-mcp", description="MCP server for observing a running DelegateMQ system.")
    ap.add_argument("--version", action="version", version=f"%(prog)s {__version__}")
    ap.add_argument("--spy-port", type=int, default=9999, help="SpyReporter/SpyBridge port (dmq-spy's), default 9999")
    ap.add_argument("--node-port", type=int, default=9998, help="NodeReporter/NodeBridge port (dmq-monitor's), default 9998")
    ap.add_argument("--bind", default="0.0.0.0", help="address to listen on, default all")
    ap.add_argument("--multicast-group", default=None, help="join this multicast group (e.g. 239.0.0.1)")
    ap.add_argument("--interface", default="0.0.0.0", help="local interface for the multicast group")
    ap.add_argument("--mqtt-broker", default=None,
                    help="MQTT broker of the application's MqttBridge (tcp://host:1883); adds mqtt_state")
    ap.add_argument("--mqtt-prefix", default="dmq", help="the MqttBridge's topicPrefix (Options::topicPrefix)")
    ap.add_argument("--allow-commands", action="store_true",
                    help="add send_command, which drives the system through accepted topics (needs --mqtt-broker)")
    ap.add_argument("--command-topics", default="",
                    help="comma-separated topics or patterns send_command may use, e.g. 'thermostat/*' "
                         "(default: every topic the application accepts)")
    ap.add_argument("--max-commands-per-minute", type=int, default=30, help="send_command rate limit, default 30")
    args = ap.parse_args()
    if args.allow_commands and not args.mqtt_broker:
        ap.error("--allow-commands needs --mqtt-broker: commands go through the application's MqttBridge")

    global MQTT
    if args.mqtt_broker:
        try:
            import dmq_mqtt
            MQTT = dmq_mqtt.MqttLink(args.mqtt_broker, args.mqtt_prefix)
        except ImportError:
            ap.error("--mqtt-broker needs paho-mqtt: pip install \"dmq-mcp[mqtt]\" "
                     "(from a clone: pip install -r tools/mcp/requirements.txt)")
        except ValueError as e:
            ap.error(str(e))
        mcp.tool(annotations=READ_ONLY)(mqtt_state)
        if args.allow_commands:
            COMMANDS.allowed = True
            COMMANDS.patterns = [p.strip() for p in args.command_topics.split(",") if p.strip()]
            COMMANDS.per_minute = max(1, args.max_commands_per_minute)
            mcp.tool(annotations=ToolAnnotations(readOnlyHint=False, destructiveHint=True,
                                                 idempotentHint=False, openWorldHint=True))(send_command)

    ports = {args.spy_port, args.node_port}
    for port in ports:
        threading.Thread(target=listen, args=(port, args.bind, args.multicast_group, args.interface),
                         daemon=True, name=f"udp-{port}").start()
    mcp.run()   # stdio
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
