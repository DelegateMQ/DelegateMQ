#!/usr/bin/env python3
"""Build, flash and run the tcp-mcu sample: ArmLwipTcpTransport on an
ESP32-S3-DevKitC-1 over Wi-Fi, driven by the PC host (host/).

    python run.py                   build the firmware (pio) and the host
                                    (cmake), flash, reset, wait for the board's
                                    address on its console, run the host
    python run.py --no-build        flash and run the existing builds
    python run.py --no-flash        don't build or flash: reset and run
    python run.py --board-ip <ip>   don't reset or read the console: run the
                                    host against a board that is already up
    python run.py --no-connect-back skip test 6 (the board connecting back to
                                    the PC), e.g. when a firewall blocks it

Set the Wi-Fi SSID and password first: pio run -t menuconfig in esp32s3/
("tcp-mcu" menu). They land in esp32s3/sdkconfig.esp32s3, which git ignores.

The board has two USB-C ports: "USB" (Espressif VID 0x303A) flashes, "UART"
(CH343/CP210x/FTDI bridge) is the console and resets the chip through RTS.
--usb-port and --uart-port name them by hand.

Passes when the host prints ALL TESTS PASSED and the console shows no panic.
Exit status: 0 pass, 1 fail. Needs PlatformIO (pio), CMake and pyserial.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
FW_DIR = os.path.join(HERE, "esp32s3")
HOST_DIR = os.path.join(HERE, "host")
ESPRESSIF_VID = 0x303A
UART_BRIDGE_VIDS = {0x1A86: "CH34x", 0x10C4: "CP210x", 0x0403: "FTDI"}
CONSOLE_BAUD = 115200
READY_TIMEOUT = 60
FAILURES = ["Guru Meditation", "abort() was called", "Backtrace:", "assert failed", "TCPMCU FAIL"]


def find_pio():
    for candidate in (shutil.which("pio"),
                      os.path.expanduser("~/.platformio/penv/Scripts/pio.exe"),
                      os.path.expanduser("~/.platformio/penv/bin/pio")):
        if candidate and os.path.isfile(candidate):
            return candidate
    return None


def find_ports():
    from serial.tools import list_ports
    usb = uart = None
    for p in list_ports.comports():
        if p.vid == ESPRESSIF_VID and usb is None:
            usb = p.device
        elif p.vid in UART_BRIDGE_VIDS and uart is None:
            uart = p.device
    return usb, uart


def host_exe():
    for rel in ("build/Release/tcp_mcu_host.exe", "build/tcp_mcu_host", "build/Debug/tcp_mcu_host.exe"):
        path = os.path.join(HOST_DIR, rel)
        if os.path.isfile(path):
            return path
    return None


def build_host():
    print("Building the host (cmake)", flush=True)
    for cmd in (["cmake", "-S", ".", "-B", "build"],
                ["cmake", "--build", "build", "--config", "Release"]):
        r = subprocess.run(cmd, cwd=HOST_DIR, capture_output=True, text=True)
        if r.returncode != 0:
            print((r.stdout + r.stderr)[-4000:])
            sys.exit("host build failed")


class Console:
    """Reads the board's console on a thread, echoing it with a prefix."""

    def __init__(self, port):
        import serial
        last = None
        for _ in range(10):
            s = serial.Serial()
            s.port, s.baudrate, s.timeout = port, CONSOLE_BAUD, 0.2
            s.dtr = False
            s.rts = False
            try:
                s.open()
                break
            except serial.SerialException as exc:
                last, s = exc, None
                time.sleep(0.2)
        if s is None:
            raise last
        self.port = port
        self.serial = s
        self.text = ""
        self.lock = threading.Lock()
        self.stop = False
        self.thread = threading.Thread(target=self._run, daemon=True)

    def reset(self):
        # RTS drives EN; dtr = False after each change for Windows usbser.sys
        self.serial.reset_input_buffer()
        self.serial.rts = True
        self.serial.dtr = False
        time.sleep(0.1)
        self.serial.rts = False
        self.serial.dtr = False

    def start(self):
        self.thread.start()

    def _run(self):
        line = ""
        while not self.stop:
            chunk = self.serial.read(512).decode("ascii", "replace")
            if not chunk:
                continue
            with self.lock:
                self.text += chunk
            line += chunk
            while "\n" in line:
                one, line = line.split("\n", 1)
                print("  board| " + one.rstrip(), flush=True)

    def snapshot(self):
        with self.lock:
            return self.text

    def close(self):
        self.stop = True
        self.thread.join(timeout=2)
        self.serial.close()


def main():
    try:
        sys.stdout.reconfigure(errors="replace")
    except AttributeError:
        pass
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--usb-port")
    ap.add_argument("--uart-port")
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("--no-flash", action="store_true")
    ap.add_argument("--board-ip")
    ap.add_argument("--no-connect-back", action="store_true")
    args = ap.parse_args()

    if not args.no_build and not args.no_flash and not args.board_ip:
        pio = find_pio()
        if not pio:
            sys.exit("PlatformIO (pio) not found")
        print("Building the firmware (pio run)", flush=True)
        r = subprocess.run([pio, "run"], cwd=FW_DIR, capture_output=True, text=True)
        if r.returncode != 0:
            print((r.stdout + r.stderr)[-4000:])
            sys.exit("pio run failed")
    if not args.no_build or host_exe() is None:
        build_host()
    exe = host_exe()

    console = None
    board_ip = args.board_ip
    if not board_ip:
        usb, uart = find_ports()
        usb, uart = args.usb_port or usb, args.uart_port or uart
        if not args.no_flash:
            if not usb:
                sys.exit("Board's USB port not found; pass --usb-port")
            pio = find_pio()
            print(f"Flashing through {usb}", flush=True)
            r = subprocess.run([pio, "run", "-t", "nobuild", "-t", "upload", "--upload-port", usb],
                               cwd=FW_DIR, capture_output=True, text=True)
            if r.returncode != 0:
                print((r.stdout + r.stderr)[-4000:])
                sys.exit("upload failed")
        # Prefer the UART bridge; fall back to the chip's USB-Serial/JTAG port
        # (ESP-IDF's secondary console) if it is missing or its Windows driver
        # refuses to open (a wedged CH343 returns ERROR_INVALID_FUNCTION)
        import serial
        for port in [p for p in (uart, usb) if p]:
            try:
                console = Console(port)
                break
            except serial.SerialException as exc:
                print(f"Console port {port} unavailable ({exc})", flush=True)
        if console is None:
            sys.exit("No console port; pass --uart-port or --board-ip")
        console.reset()
        console.start()
        print(f"Console on {console.port}; waiting for the board to join Wi-Fi", flush=True)
        end = time.time() + READY_TIMEOUT
        while time.time() < end:
            text = console.snapshot()
            m = re.search(r"TCPMCU READY ip=(\d+\.\d+\.\d+\.\d+)", text)
            if m:
                board_ip = m.group(1)
                break
            if any(f in text for f in FAILURES):
                break
            time.sleep(0.2)
        if not board_ip:
            console.close()
            print("\nFAIL: the board didn't report READY")
            return 1

    cmd = [exe, board_ip]
    if args.no_connect_back:
        cmd.append("--no-connect-back")
    print(f"\nRunning {' '.join(cmd)}\n", flush=True)
    host = subprocess.run(cmd)

    found = []
    if console:
        time.sleep(6)   # one more STATS line from the board
        found = [f for f in FAILURES if f in console.snapshot()]
        console.close()
    if found:
        print("Failure on the board's console:", found)
    ok = host.returncode == 0 and not found
    print("\nPASS" if ok else "\nFAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
