# main.py — Python client for DelegateMQ cross-language interop demonstration.
#
# This application receives sensor data from and sends commands to a C++ server 
# using the DelegateMQ native core DLL and the DmqDataBus Python wrapper.
#
# Requirements:
# - DmqInterop.dll (Windows) or libDmqInterop.so (Linux) must be built.
# - pip install msgpack

import sys
import os
import time
import msgpack

# Add interop/python to path so we can find dmq_databus
sys.path.append(os.path.abspath(os.path.join(os.path.dirname(__file__), "../../../interop/python")))

from dmq_databus import DmqDataBus, SendStatus, ErrorCode

# 1. Configuration: Match these with the C++ Server settings
SERVER_HOST = "127.0.0.1"
DATA_RECV_PORT = 8000 # Server's multicast PUB port
CMD_SEND_PORT = 8002  # Server's unicast SUB port for this client (C# uses 8001)
MULTICAST_GROUP = "239.1.1.50"  # Must match C++ server and C# client

# Topic IDs (Must match C++ and C# definitions)
SENSOR_DATA_ID = 100
COMMAND_ID = 101

def find_dll():
    """Helper to find the DmqInterop library in common build locations."""
    base_dir = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../../interop/native/build/bin"))
    
    if sys.platform == "win32":
        # Check Release then Debug on Windows
        paths = [
            os.path.join(base_dir, "Release/DmqInterop.dll"),
            os.path.join(base_dir, "Debug/DmqInterop.dll")
        ]
    else:
        # Check standard Linux build location
        # Shared libraries (.so) usually go to ARCHIVE/LIBRARY_OUTPUT_DIRECTORY (lib)
        lib_dir = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../../interop/native/build/lib"))
        paths = [
            os.path.join(lib_dir, "libDmqInterop.so"),
            os.path.join(lib_dir, "Debug/libDmqInterop.so")
        ]

    # Otherwise the copy build_all.py leaves in interop/python (it builds
    # interop/native into out/<platform>/, not interop/native/build)
    py_dir = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../../interop/python"))
    paths.append(os.path.join(py_dir, "DmqInterop.dll" if sys.platform == "win32" else "libDmqInterop.so"))

    for p in paths:
        if os.path.exists(p):
            return p
    return None

# Optional run time in seconds (python main.py [seconds]); 0 = until Ctrl+C
DURATION = int(sys.argv[1]) if len(sys.argv) > 1 else 0

# Counted by the callbacks, reported at the end of a timed run
counts = {"sensor": 0, "acked": 0}

def on_sensor_data(payload):
    """Callback invoked when sensor data arrives from the C++ server."""
    # SensorData: [id, value] (Matches C++ MSGPACK_DEFINE order)
    data = msgpack.unpackb(payload)
    counts["sensor"] += 1
    print(f"[RECV] SensorData: id={data[0]} val={data[1]}")

def on_send_status(remote_id, seq, status):
    """Delivery outcome of a sent command, matched to send() by sequence number."""
    if status == SendStatus.ACKED:
        counts["acked"] += 1
        print(f"[ACK]  Command seq={seq} acknowledged by server")
    elif status == SendStatus.TIMEOUT:
        print(f"[WARN] Command seq={seq} not acknowledged yet; retrying")
    else:
        print(f"[FAIL] Command seq={seq} not delivered after retries (is the server running?)")

def on_error(code, remote_id, message):
    """
    Every error: the native core's (e.g. TRANSPORT when a port can't be bound),
    the C++ library's (LIBRARY), rejected incoming frames (RECEIVE, rate-limited)
    and exceptions in our own callbacks (CALLBACK).
    """
    name = code.name if isinstance(code, ErrorCode) else str(code)
    print(f"[ERROR] {name} (remote ID {remote_id}): {message}")

def on_log(level, tag, message):
    """The C++ library's log lines (DMQ_LOG_*); without this they go to stdout."""
    print(f"[LOG]  {level.name} {tag}: {message}")

def main():
    print("Starting Python Interop Sample...")
    
    # 2. Locate and load the native interop core
    dll_path = find_dll()
    if not dll_path:
        print("ERROR: Could not find DmqInterop library. Please build interop/native first.")
        sys.exit(1)

    try:
        bus = DmqDataBus(dll_path)
    except Exception as e:
        print(f"ERROR: Failed to load native library: {e}")
        sys.exit(1)

    # 3. Setup: Register interest and start transport
    # Note: callbacks can be registered before or after start()
    bus.register_callback(SENSOR_DATA_ID, on_sensor_data)
    bus.register_status_callback(on_send_status)
    bus.register_error_callback(on_error)
    bus.register_log_callback(on_log)

    # Commands are reliable by default: tracked until the server ACKs them and
    # resent on timeout (defaults: 2 s timeout, 3 retries). To change:
    # bus.set_reliability(timeout_ms=1000, max_retries=5)

    # Node ID sent in every header. The C# and Python clients send the same
    # command IDs to one server, so each needs its own ID for the server's
    # duplicate filter to tell them apart.
    bus.set_node_id(11)
    
    try:
        # Start the background native receive loop
        bus.start(SERVER_HOST, DATA_RECV_PORT, CMD_SEND_PORT, MULTICAST_GROUP)
    except Exception as e:
        print(f"ERROR: {e}")
        sys.exit(1)

    # 4. Main Loop: Toggle server polling rate every 5 seconds
    print("Running polling rate toggle loop (Press Ctrl+C to exit)...")
    polling_rate = 250
    deadline = time.time() + DURATION
    try:
        while DURATION == 0 or time.time() < deadline:
            # Command: [pollingRateMs]. Send serialized command to the C++ server
            # via the DLL; the returned sequence number tags its status callbacks.
            seq = bus.send(COMMAND_ID, [polling_rate])
            print(f"[SEND] Command seq={seq}: pollingRateMs={polling_rate}")
            
            # Toggle between 250 and 1000ms
            polling_rate = 1000 if polling_rate == 250 else 250
            
            # Wait 5 s before the next command, or less at the end of a timed run
            time.sleep(5 if DURATION == 0 else max(0.0, min(5.0, deadline - time.time())))
    except KeyboardInterrupt:
        print("\nStopping...")
    finally:
        # 5. Cleanup: Shut down native threads and close ports. A command still
        # awaiting its ACK is reported as DELIVERY_FAILED before stop() returns.
        bus.stop()

    if DURATION > 0:
        print(f"Received {counts['sensor']} sensor messages, {counts['acked']} commands acknowledged")
        # A timed run fails if either direction didn't work
        sys.exit(0 if counts["sensor"] > 0 and counts["acked"] > 0 else 1)

if __name__ == "__main__":
    main()
