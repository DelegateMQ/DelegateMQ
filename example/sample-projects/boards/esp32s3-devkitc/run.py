#!/usr/bin/env python3
"""Build, flash and check the ESP32-S3-DevKitC-1 demo.

    python run.py                 build (pio run), flash through the board's
                                  "USB" port, reset it through the "UART" port
                                  and check the startup on its console
    python run.py --no-build      flash and check only
    python run.py --check         exit 0 if the board is connected, 2 if not

The board has two USB-C ports:
- "USB": the ESP32-S3's own USB-Serial/JTAG (Espressif VID 0x303A), used to
  flash (a CH343 bridge at 921600 baud can fail an upload with "Invalid head of
  packet"), and also usable as the console via ESP-IDF's secondary
  USB-Serial/JTAG console (CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG=y).
- "UART": the USB-to-UART bridge (CH343, CP210x or FTDI), preferred for the
  console at 115200 when present and openable; if missing or its Windows driver
  fails to open (e.g. CH343 ERROR_INVALID_FUNCTION), falls back to "USB".
--usb-port and --uart-port name them by hand.

The firmware runs the DelegateMQ test suite first (os/freertos-esp32's
EspTests.cpp, the tests the ESP32 runs under QEMU), then the demo. A run
passes if the console shows ALL TESTS PASSED, then each demo step (the
synchronous call, the async call to AppThread, the async-wait result, the
signal reaching LogThread), and no panic.

While the tests run, the firmware prints a heartbeat line ("[HB] ...") every
5 s from its highest-priority task. They're left out of the checks. If the
output stops, the heartbeat tells why: heartbeats after the tests' last line
mean the board hung (the last one gives the test task's state); no heartbeat
either means the console capture, or the whole board, stopped. The heartbeat
ends with the suite ("[HB] done"), so a stop in the demo is reported as such.
A test hung while holding the stdout lock also stops the heartbeat, and then
looks like a stopped console.

Exit status: 0 pass, 1 fail (--check: 0 connected, 2 not).
Needs PlatformIO (pio) and pyserial.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ESPRESSIF_VID = 0x303A
UART_BRIDGE_VIDS = {0x1A86: "CH34x", 0x10C4: "CP210x", 0x0403: "FTDI"}
CONSOLE_BAUD = 115200
READ_TIMEOUT = 180          # the test suite, then the demo's startup

# Lines the console must show, in this order: the board, the DelegateMQ test
# suite (os/freertos-esp32's EspTests.cpp), then each demo step (main/main.cpp)
EXPECTED = [
    "DelegateMQ on esp32s3",
    "ALL TESTS PASSED",
    "Add(2, 3) = 5",
    "[AppThread] SetColour: blue",
    "colour is blue",
    "(async subscriber): 1 blue",
    "Running: the LED blinks",
]
UNORDERED = {"(async subscriber): 1 blue"}    # runs on LogThread, concurrently
# A failed check aborts (DMQ_ASSERT_TRUE -> FaultHandler -> abort()), and the
# panic handler halts (CONFIG_ESP_SYSTEM_PANIC_PRINT_HALT)
FAILURES = ["Guru Meditation", "abort() was called", "Backtrace:", "assert failed"]
# A heartbeat line starts with its own newline (main/main.cpp), so removing
# the whole match rejoins a test line it interrupted
HEARTBEAT = re.compile(r"\r?\n\[HB\][^\n]*\n")


def diagnose_stop(text, silent_for):
    """Why the output stopped before the expected lines: from the heartbeats
    after the last test line."""
    lines = [l.strip() for l in text.splitlines() if l.strip()]
    if "[HB] done" in lines:
        after = lines[lines.index("[HB] done") + 1:]
        last = after[-1] if after else "[HB] done"
        return (f"Stopped after the test suite, in the demo (no heartbeat there), "
                f"after {last!r}")
    trailing = []
    while lines and lines[-1].startswith("[HB]"):
        trailing.append(lines.pop())
    last = lines[-1] if lines else "(nothing)"
    if len(trailing) >= 2:
        return (f"Board hung: {len(trailing)} heartbeats after the tests' last line "
                f"({last!r}); last heartbeat: {trailing[0]!r}")
    if not any(l.startswith("[HB]") for l in text.splitlines()):
        return f"No heartbeat at all; output stopped after {last!r}"
    return (f"Console went silent {silent_for:.0f} s before the end, heartbeat included, "
            f"after {last!r}: the console capture (or the whole board) stopped")


def find_pio():
    for candidate in (shutil.which("pio"),
                      os.path.expanduser("~/.platformio/penv/Scripts/pio.exe"),
                      os.path.expanduser("~/.platformio/penv/bin/pio")):
        if candidate and os.path.isfile(candidate):
            return candidate
    return None


def find_ports():
    """(usb_port, uart_port): the ESP32-S3's own USB port, and a USB-UART
    bridge port. Either is None if missing."""
    from serial.tools import list_ports
    usb = uart = None
    for p in list_ports.comports():
        if p.vid == ESPRESSIF_VID and usb is None:
            usb = p.device
        elif p.vid in UART_BRIDGE_VIDS and uart is None:
            uart = p.device
    return usb, uart


def main():
    # A panic dump can hold bytes the Windows console's code page can't print
    try:
        sys.stdout.reconfigure(errors="replace")
    except AttributeError:
        pass
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--usb-port", help="the board's \"USB\" port (default: the Espressif USB device)")
    ap.add_argument("--uart-port", help="the board's \"UART\" port (default: a CH34x/CP210x/FTDI bridge)")
    ap.add_argument("--no-build", action="store_true", help="flash the existing build")
    ap.add_argument("--check", action="store_true", help="only report whether the board is connected")
    args = ap.parse_args()

    usb, uart = find_ports()
    usb, uart = args.usb_port or usb, args.uart_port or uart
    if args.check:
        connected = usb is not None
        print(f"ESP32-S3 {'connected' if connected else 'not connected'} (USB {usb}, UART {uart})")
        return 0 if connected else 2
    if not usb:
        sys.exit(f"Board not found (USB port {usb}, UART port {uart}); pass --usb-port")
    pio = find_pio()
    if not pio:
        sys.exit("PlatformIO (pio) not found")

    if not args.no_build:
        print("Building (pio run)", flush=True)
        r = subprocess.run([pio, "run"], cwd=HERE, capture_output=True, text=True)
        if r.returncode != 0:
            print((r.stdout + r.stderr)[-4000:])
            sys.exit("pio run failed")

    print(f"Flashing through {usb}", flush=True)
    r = subprocess.run([pio, "run", "-t", "nobuild", "-t", "upload", "--upload-port", usb],
                       cwd=HERE, capture_output=True, text=True)
    if r.returncode != 0:
        print((r.stdout + r.stderr)[-4000:])
        sys.exit("upload failed")

    import serial   # pyserial

    def open_console(port, retries=10, delay=0.2):
        # Open the console with RTS and DTR released (DTR low would hold GPIO0 for
        # the bootloader); retry briefly if the OS is still releasing the port
        # right after esptool exits.
        last_err = None
        for attempt in range(retries):
            s = serial.Serial()
            s.port, s.baudrate, s.timeout = port, CONSOLE_BAUD, 0.2
            s.dtr = False
            s.rts = False
            try:
                s.open()
                return s
            except serial.SerialException as exc:
                last_err = exc
                if attempt + 1 < retries:
                    time.sleep(delay)
        raise last_err

    # Prefer the UART bridge when available; fall back to the ESP32-S3's own
    # USB-Serial/JTAG port (which carries the secondary console and supports
    # RTS reset) if no UART bridge is connected or its driver refuses open
    # (e.g. wedged WCH CH343 returning ERROR_INVALID_FUNCTION on Windows).
    console = None
    console_port = None
    if args.uart_port:
        console = open_console(args.uart_port)
        console_port = args.uart_port
    else:
        if uart:
            try:
                console = open_console(uart, retries=3, delay=0.2)
                console_port = uart
            except serial.SerialException as exc:
                print(f"UART port {uart} unavailable ({exc}); falling back to {usb}", flush=True)
        if console is None:
            console = open_console(usb)
            console_port = usb

    # Pulse RTS: drives EN / USB_UART_CHIP_RESET for a clean reset that prints
    # the whole startup. Setting dtr = False after each rts change works around
    # Windows usbser.sys, which only sends USB SET_CONTROL_LINE_STATE on DTR
    # updates (harmless no-op on hardware UART bridges).
    console.reset_input_buffer()
    console.rts = True
    console.dtr = False
    time.sleep(0.1)
    console.rts = False
    console.dtr = False
    print(f"Console on {console_port} at {CONSOLE_BAUD}\n", flush=True)

    # Until the demo's last startup line (plus a moment for the async
    # subscriber), a failure, or the timeout
    raw = ""
    text = ""
    done_at = None
    last_rx = time.time()
    end = time.time() + READ_TIMEOUT
    while time.time() < end:
        chunk = console.read(512).decode("ascii", "replace")
        if chunk:
            print(chunk, end="", flush=True)
            raw += chunk
            text = HEARTBEAT.sub("", raw)
            last_rx = time.time()
        if done_at is None and (EXPECTED[-1] in text or any(f in text for f in FAILURES)):
            done_at = time.time() + 2
        if done_at is not None and time.time() > done_at:
            break
    console.close()
    print()

    missing = [e for e in EXPECTED if e not in text]
    found_failures = [f for f in FAILURES if f in text]
    # The sequential steps must be in order; the async subscriber (LogThread)
    # may print before or after the async-wait result
    ordered = [e for e in EXPECTED if e not in UNORDERED]
    order_ok = not missing and all(text.index(a) < text.index(b) for a, b in zip(ordered, ordered[1:]))
    if missing:
        print("Missing from the console:", missing)
        if not found_failures:
            print(diagnose_stop(raw, time.time() - last_rx))
    if found_failures:
        print("Failure on the console:", found_failures)
    if not missing and not order_ok:
        print("Startup steps out of order")
    ok = not missing and not found_failures and order_ok
    print("\nPASS" if ok else "\nFAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
