#!/usr/bin/env python3
"""Build (optional), flash the ESP32-S3-DevKitC-1 stress firmware, wait for its
Wi-Fi IP on the UART console, and run the Windows/Linux host stress test while
watching the UART console for panics or watchdog faults.

Examples:
    python run.py                         # build + flash + run 30s stress test
    python run.py --duration 60           # run 60s stress test
    python run.py --no-flash              # skip build/flash, reset & run
    python run.py --board 192.168.0.241 --no-flash  # skip UART discovery too

Wi-Fi credentials are NEVER stored in tracked files. If firmware/sdkconfig.esp32s3
does not exist yet, this script can either:
  1. Copy CONFIG_APP_WIFI_SSID / PASSWORD locally from
     example/pumptron/controller/platform/esp32s3/sdkconfig.esp32s3 (gitignored),
  2. Write values passed via --ssid / --password to gitignored firmware/sdkconfig.esp32s3, or
  3. Prompt you to run 'pio run -t menuconfig' inside firmware/.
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
REPO_ROOT = os.path.normpath(os.path.join(HERE, "..", "..", ".."))
FW_DIR = os.path.join(HERE, "firmware")
ESPRESSIF_VID = 0x303A
UART_BRIDGE_VIDS = {0x1A86: "CH34x", 0x10C4: "CP210x", 0x0403: "FTDI"}
CONSOLE_BAUD = 115200
PANIC_MARKERS = [
    "Guru Meditation",
    "abort() was called",
    "Backtrace:",
    "assert failed",
    "Task watchdog got triggered",
    "stack overflow",
    "CPU halted",
]


def find_pio():
    for candidate in (
        shutil.which("pio"),
        os.path.expanduser("~/.platformio/penv/Scripts/pio.exe"),
        os.path.expanduser("~/.platformio/penv/bin/pio"),
    ):
        if candidate and os.path.isfile(candidate):
            return candidate
    sys.exit("PlatformIO (pio) not found on PATH or ~/.platformio/penv")


def find_ports():
    from serial.tools import list_ports
    usb = uart = None
    for p in list_ports.comports():
        if p.vid == ESPRESSIF_VID and usb is None:
            usb = p.device
        elif p.vid in UART_BRIDGE_VIDS and uart is None:
            uart = p.device
    return usb, uart


def find_host_exe(host_build_dir):
    exe = "esp32s3_stress_host.exe" if os.name == "nt" else "esp32s3_stress_host"
    candidates = [
        os.path.join(host_build_dir, "Release", exe),
        os.path.join(host_build_dir, "Debug", exe),
        os.path.join(host_build_dir, exe),
    ]
    for c in candidates:
        if os.path.isfile(c):
            return c
    sys.exit(f"{exe} not found under {host_build_dir}; build host first.")


def extract_wifi_config(sdkconfig_path):
    if not os.path.isfile(sdkconfig_path):
        return None, None
    ssid = pw = None
    with open(sdkconfig_path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            m = re.match(r'^CONFIG_APP_WIFI_SSID="(.*)"\s*$', line)
            if m:
                ssid = m.group(1)
            m = re.match(r'^CONFIG_APP_WIFI_PASSWORD="(.*)"\s*$', line)
            if m:
                pw = m.group(1)
    return ssid, pw


def upsert_wifi_sdkconfig(sdkconfig_path, ssid, pw):
    lines = []
    if os.path.isfile(sdkconfig_path):
        with open(sdkconfig_path, "r", encoding="utf-8", errors="replace") as f:
            lines = [
                ln for ln in f
                if not ln.startswith("CONFIG_APP_WIFI_SSID=")
                and not ln.startswith("CONFIG_APP_WIFI_PASSWORD=")
            ]
    else:
        defaults = os.path.join(FW_DIR, "sdkconfig.defaults")
        if os.path.isfile(defaults):
            with open(defaults, "r", encoding="utf-8", errors="replace") as f:
                lines = f.readlines()
    if lines and not lines[-1].endswith("\n"):
        lines[-1] += "\n"
    lines.append(f'CONFIG_APP_WIFI_SSID="{ssid}"\n')
    lines.append(f'CONFIG_APP_WIFI_PASSWORD="{pw or ""}"\n')
    with open(sdkconfig_path, "w", encoding="utf-8", newline="\n") as f:
        f.writelines(lines)


def ensure_wifi_credentials(cli_ssid, cli_password):
    local_cfg = os.path.join(FW_DIR, "sdkconfig.esp32s3")
    if cli_ssid:
        upsert_wifi_sdkconfig(local_cfg, cli_ssid, cli_password or "")
        print(f"Wrote Wi-Fi SSID '{cli_ssid}' to gitignored {os.path.basename(local_cfg)}")
        return

    ssid, _ = extract_wifi_config(local_cfg)
    if ssid:
        return

    # Local convenience: reuse SSID/password from Pumptron's gitignored sdkconfig.esp32s3 if present
    pumptron_cfg = os.path.join(
        REPO_ROOT, "example", "pumptron", "controller", "platform", "esp32s3", "sdkconfig.esp32s3"
    )
    p_ssid, p_pw = extract_wifi_config(pumptron_cfg)
    if p_ssid:
        upsert_wifi_sdkconfig(local_cfg, p_ssid, p_pw or "")
        print(f"Copied local Wi-Fi credentials (SSID '{p_ssid}') from Pumptron's gitignored sdkconfig.esp32s3")
        return

    sys.exit(
        "No Wi-Fi SSID configured in firmware/sdkconfig.esp32s3.\n"
        "Set it with: cd firmware && pio run -t menuconfig (ESP32-S3 Stress Test menu)\n"
        "Or pass:     python run.py --ssid <SSID> --password <PASSWORD>"
    )


def reset_via_uart(ser):
    """Pulse RTS on the CH343/CP210x UART bridge to cleanly reset ESP32-S3."""
    ser.dtr = False
    ser.rts = True
    time.sleep(0.1)
    ser.rts = False


def main():
    try:
        sys.stdout.reconfigure(errors="replace")
    except AttributeError:
        pass

    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host-dir", default=os.path.join(HERE, "build-host"))
    ap.add_argument("--no-build", action="store_true", help="skip pio build (still flashes unless --no-flash)")
    ap.add_argument("--no-flash", action="store_true", help="skip build and flash")
    ap.add_argument("--board", help="board IP (if omitted, read from UART banner)")
    ap.add_argument("--usb-port", help="ESP32-S3 native USB port (for flashing)")
    ap.add_argument("--uart-port", help="ESP32-S3 UART bridge port (for console + reset)")
    ap.add_argument("--ssid", help="write Wi-Fi SSID to gitignored firmware/sdkconfig.esp32s3")
    ap.add_argument("--password", help="write Wi-Fi password to gitignored firmware/sdkconfig.esp32s3")
    ap.add_argument("--duration", type=int, default=30, help="stress test duration in seconds")
    ap.add_argument("--threads", type=int, default=2, help="host publisher threads")
    ap.add_argument("--window", type=int, default=8, help="initial in-flight window")
    ap.add_argument("--max-window", type=int, default=24, help="max AIMD window")
    ap.add_argument("--timeout-ms", type=int, default=400, help="in-flight packet timeout (ms)")
    ap.add_argument("--max-loss", type=float, default=2.0, help="max tolerated Wi-Fi UDP loss %%")
    ap.add_argument("--fixed-window", action="store_true", help="disable AIMD auto-window")
    ap.add_argument("--local-ip", help="override host IPv4 address")
    args = ap.parse_args()

    host_exe = find_host_exe(args.host_dir)

    if not args.no_flash:
        ensure_wifi_credentials(args.ssid, args.password)
        pio = find_pio()
        auto_usb, auto_uart = find_ports()
        usb_port = args.usb_port or auto_usb
        if not usb_port:
            sys.exit("ESP32-S3 native USB port (VID 0x303A) not found; pass --usb-port")
        pio_cmd = [pio, "run", "-t", "upload", "--upload-port", usb_port]
        if args.no_build:
            pio_cmd = [pio, "run", "-t", "nobuild", "-t", "upload", "--upload-port", usb_port]
        print("+", " ".join(pio_cmd), flush=True)
        res = subprocess.run(pio_cmd, cwd=FW_DIR)
        if res.returncode != 0:
            sys.exit(f"PlatformIO build/upload failed ({res.returncode})")

    board_ip = args.board
    console = None
    stop_uart = threading.Event()
    uart_thread = None
    panic_lines = []

    auto_usb, auto_uart = find_ports()
    uart_port = args.uart_port or auto_uart

    if uart_port:
        import serial
        print(f"Console UART {uart_port} @ {CONSOLE_BAUD}", flush=True)
        console = serial.Serial()
        console.port = uart_port
        console.baudrate = CONSOLE_BAUD
        console.timeout = 0.2
        console.dtr = False
        console.rts = False
        console.open()

        ready_event = threading.Event()
        discovered = {"ip": board_ip}

        def uart_reader():
            buf = b""
            while not stop_uart.is_set():
                chunk = console.read(256)
                for b in chunk:
                    if b == 10:
                        line = buf.decode("ascii", "replace").rstrip("\r")
                        buf = b""
                        if line:
                            print(f"[BOARD] {line}", flush=True)
                            for marker in PANIC_MARKERS:
                                if marker in line:
                                    panic_lines.append(line)
                                    ready_event.set()
                            m = re.search(r"ESP32S3 STRESS READY IP=(\d+\.\d+\.\d+\.\d+)", line)
                            if m and m.group(1) != "0.0.0.0":
                                discovered["ip"] = m.group(1)
                                ready_event.set()
                    else:
                        buf += bytes([b])

        uart_thread = threading.Thread(target=uart_reader, daemon=True)
        uart_thread.start()

        if not args.no_flash or not board_ip:
            console.reset_input_buffer()
            print("Resetting ESP32-S3 via UART RTS and waiting for Wi-Fi IP...", flush=True)
            reset_via_uart(console)
            if not ready_event.wait(timeout=35.0):
                stop_uart.set()
                console.close()
                sys.exit("Timed out waiting for ESP32S3 STRESS READY banner")
            if panic_lines:
                time.sleep(0.3)
                stop_uart.set()
                console.close()
                sys.exit("ESP32-S3 panicked during boot (see [BOARD] output above)")
            board_ip = discovered["ip"]
    elif not board_ip:
        sys.exit("No UART console port found and --board <ip> not provided.")

    host_cmd = [
        host_exe,
        "--board", board_ip,
        "--duration", str(args.duration),
        "--threads", str(args.threads),
        "--window", str(args.window),
        "--max-window", str(args.max_window),
        "--timeout-ms", str(args.timeout_ms),
        "--max-loss", str(args.max_loss),
    ]
    if args.fixed_window:
        host_cmd.append("--fixed-window")
    if args.local_ip:
        host_cmd += ["--local-ip", args.local_ip]

    print("\n+", " ".join(host_cmd), flush=True)
    rc = subprocess.run(host_cmd).returncode

    if console:
        time.sleep(0.5)
        stop_uart.set()
        if uart_thread:
            uart_thread.join(timeout=1.0)
        console.close()

    if panic_lines:
        print("\n[FAILURE] ESP32-S3 panic/assert detected on UART console:", file=sys.stderr)
        for ln in panic_lines[:5]:
            print(f"  {ln}", file=sys.stderr)
        return 1

    return rc


if __name__ == "__main__":
    sys.exit(main())
