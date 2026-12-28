"""
main.py — Python DataBus interop client.

Receives DataMsg (sensor/actuator data) from and sends CommandMsg (polling
rate) to the C++ DataBus Interop Server in ../server/.

Uses the generic DmqDataBus library from interop/python/.

Requirements:
    pip install msgpack

Start the C++ server first, then:
    python main.py [duration_seconds]
"""

import os
import sys
import time

# Locate the interop library relative to this file's position in the repo
_INTEROP_PATH = os.path.normpath(
    os.path.join(os.path.dirname(__file__), "../../../../../interop/python")
)
sys.path.insert(0, _INTEROP_PATH)

from dmq_databus import DmqDataBus
from serializer import pack, unpack

# ---------------------------------------------------------------------------
# Configuration — must match C++ server (SystemIds.h, CMakeLists.txt ports)
# ---------------------------------------------------------------------------
SERVER_HOST    = "127.0.0.1"
DATA_RECV_PORT = 8000    # C++ server PUBs DataMsg here  — we bind and receive
CMD_SEND_PORT  = 8001    # C++ server SUBs CommandMsg here — we send

# The C++ server in ../server/ sends DataMsg to this multicast group on
# DATA_RECV_PORT; DmqDataBus's recv side joins it, so any number of clients
# receive each DataMsg. Must match MULTICAST_GROUP in server/main.cpp.
MULTICAST_GROUP = "239.1.1.1"

DATA_MSG_ID = 100        # SystemTopic::DataMsgId
CMD_MSG_ID  = 101        # SystemTopic::CommandMsgId

DURATION = int(sys.argv[1]) if len(sys.argv) > 1 else 30

# ---------------------------------------------------------------------------
# Message helpers
# ---------------------------------------------------------------------------

def decode_data_msg(payload: bytes):
    """
    Decode DataMsg payload.
    C++ MSGPACK_DEFINE(actuators, sensors)
    Wire: [ [[id, position, voltage], ...], [[id, supplyV, readingV], ...] ]
    """
    fields    = unpack(payload)
    actuators = fields[0]   # list of [id, position, voltage]
    sensors   = fields[1]   # list of [id, supplyV, readingV]
    return actuators, sensors

def encode_command_msg(polling_rate_ms: int) -> bytes:
    """
    Encode CommandMsg payload.
    C++ MSGPACK_DEFINE(pollingRateMs)
    Wire: [pollingRateMs]
    """
    return pack(polling_rate_ms)

# ---------------------------------------------------------------------------
# Callbacks — invoked on the DmqDataBus receive thread
# ---------------------------------------------------------------------------

def on_data_msg(payload: bytes):
    actuators, sensors = decode_data_msg(payload)
    print(f"[RECV] DataMsg: {len(actuators)} actuator(s), {len(sensors)} sensor(s)")
    for a in actuators:
        print(f"  Actuator  id={a[0]}  pos={a[1]:.2f}  voltage={a[2]:.2f}V")
    for s in sensors:
        print(f"  Sensor    id={s[0]}  supply={s[1]:.2f}V  reading={s[2]:.2f}V")

# ---------------------------------------------------------------------------
# Entry point
# ---------------------------------------------------------------------------

if __name__ == "__main__":
    bus = DmqDataBus()
    # Node ID sent in every header. The C# and Python clients send the same
    # command IDs to one server, so each needs its own ID for the server's
    # duplicate filter to tell them apart.
    bus.set_node_id(11)
    bus.register_callback(DATA_MSG_ID, on_data_msg)
    # Every error the native core and the C++ library detect, and the library's log
    bus.register_error_callback(
        lambda code, remote_id, message: print(f"[ERROR] {code} (remote ID {remote_id}): {message}"))
    bus.register_log_callback(
        lambda level, tag, message: print(f"[LOG]  {level.name} {tag}: {message}"))
    bus.start(SERVER_HOST, DATA_RECV_PORT, CMD_SEND_PORT, MULTICAST_GROUP)

    print(f"DataBus Python Client — connected to {SERVER_HOST}")
    print(f"  Receiving DataMsg   on port {DATA_RECV_PORT}")
    print(f"  Sending  CommandMsg  on port {CMD_SEND_PORT}")
    print(f"  Duration: {DURATION}s")

    # Give the server a moment before sending the first command
    time.sleep(1)

    bus.send(CMD_MSG_ID, encode_command_msg(500))
    print("[SEND] CommandMsg: pollingRateMs=500")

    time.sleep(DURATION - 1)

    bus.stop()
    print("Done.")
