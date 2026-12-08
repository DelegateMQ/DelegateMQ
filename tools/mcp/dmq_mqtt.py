"""
Module: dmq_mqtt.py
Description:
    The MCP server's optional link to an application's MqttBridge
    (tools/bridge/mqtt): reads the JSON topics the application exposes with
    JsonTopics::Expose<T>() and, when the server was started with
    --allow-commands, sends commands to the topics it accepts with
    JsonTopics::Accept<T>().

    MqttBridge topic scheme (MqttBridge.h):
        "<prefix>/<topic>"      an exposed topic's JSON (retained if latched)
        "<prefix>/<topic>/set"  a command for an accepted topic
        "<prefix>/online"       "true" while the bridge is connected, "false" (Last Will) after

    Needs paho-mqtt (pip install paho-mqtt), imported only when a broker is given.
"""

from __future__ import annotations

import collections
import json
import os
import threading
import time
from urllib.parse import urlparse

RING = 2000   # recent MQTT messages kept, for the window after a command


def parse_broker(uri: str) -> tuple[str, int]:
    """'tcp://host:1883', 'mqtt://host', 'host:1883' or 'host' -> (host, port)."""
    if "://" not in uri:
        uri = "tcp://" + uri
    u = urlparse(uri)
    if u.scheme not in ("tcp", "mqtt"):
        raise ValueError(f"unsupported broker scheme '{u.scheme}' (use tcp://host:port; TLS isn't supported)")
    if not u.hostname:
        raise ValueError(f"no host in broker URI '{uri}'")
    return u.hostname, u.port or 1883


class MqttLink:
    def __init__(self, broker: str, prefix: str) -> None:
        import paho.mqtt.client as mqtt   # optional dependency

        self.broker = broker
        self.prefix = prefix.strip("/")
        self.host, self.port = parse_broker(broker)
        self.lock = threading.Lock()
        self.connected = False
        self.last_error = ""
        self.topics: dict[str, dict] = {}            # topic (prefix removed) -> latest
        self.ring: collections.deque = collections.deque(maxlen=RING)
        self.seq = 0

        self.client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=f"dmq-mcp-{os.getpid()}")
        self.client.on_connect = self._on_connect
        self.client.on_disconnect = self._on_disconnect
        self.client.on_message = self._on_message
        self.client.reconnect_delay_set(1, 10)
        self.client.connect_async(self.host, self.port, keepalive=30)
        self.client.loop_start()

    def _on_connect(self, client, userdata, flags, reason_code, properties) -> None:
        with self.lock:
            self.connected = not reason_code.is_failure
            self.last_error = "" if self.connected else f"connect refused: {reason_code}"
        if self.connected:
            client.subscribe(f"{self.prefix}/#", qos=1)

    def _on_disconnect(self, client, userdata, flags, reason_code, properties) -> None:
        with self.lock:
            self.connected = False
            self.last_error = f"disconnected: {reason_code}"

    def _on_message(self, client, userdata, msg) -> None:
        topic = msg.topic[len(self.prefix) + 1:] if msg.topic.startswith(self.prefix + "/") else msg.topic
        text = msg.payload.decode("utf-8", errors="replace")
        try:
            value = json.loads(text)
        except ValueError:
            value = text
        now = time.time()
        with self.lock:
            self.seq += 1
            row = {"seq": self.seq, "time": now, "topic": topic, "value": value, "retained": bool(msg.retain)}
            self.ring.append(row)
            if not topic.endswith("/set"):   # our own commands echo back; they aren't state
                self.topics[topic] = row

    def state(self, prefix: str = "") -> dict:
        with self.lock:
            online = self.topics.get("online")
            return {
                "broker": self.broker, "prefix": self.prefix, "connected": self.connected,
                "last_error": self.last_error,
                "bridge_online": None if online is None else online["value"] in (True, "true"),
                "topics": [{"topic": t, "value": r["value"], "retained": r["retained"],
                            "seconds_ago": round(now - r["time"], 1)}
                           for now in (time.time(),)
                           for t, r in sorted(self.topics.items())
                           if t != "online" and t.startswith(prefix)],
            }

    def mark(self) -> int:
        with self.lock:
            return self.seq

    def since(self, seq: int) -> list[dict]:
        with self.lock:
            return [{"topic": r["topic"], "value": r["value"]} for r in self.ring
                    if r["seq"] > seq and not r["topic"].endswith("/set")]

    def publish_command(self, topic: str, payload: str, timeout: float = 5.0) -> str:
        """Publish to "<prefix>/<topic>/set" with QoS 1. Returns "" or an error."""
        with self.lock:
            if not self.connected:
                return f"not connected to {self.broker}" + (f" ({self.last_error})" if self.last_error else "")
        info = self.client.publish(f"{self.prefix}/{topic}/set", payload, qos=1, retain=False)
        info.wait_for_publish(timeout)
        return "" if info.is_published() else f"broker didn't acknowledge within {timeout} s (rc {info.rc})"
