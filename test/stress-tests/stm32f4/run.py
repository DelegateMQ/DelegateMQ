#!/usr/bin/env python3
"""Build, flash, and run the STM32F4 Discovery DelegateMQ stress test.

    python test/stress-tests/stm32f4/run.py --duration 30
    python test/stress-tests/stm32f4/run.py --duration 15 --no-build --no-flash
    python test/stress-tests/stm32f4/run.py --check

What it does:
  1. Finds the STM32F4 Discovery's ST-LINK/V2 probe by target device ID 0x413
     (STM32F405/407) so other ST-LINK probes (e.g. NUCLEO-H755ZI-Q) are never touched.
  2. Builds firmware (firmware/ -> build-fw/stm32f4_stress.elf) and host
     (host/ -> build-host/Release/stm32f4_stress_host.exe) unless --no-build.
  3. Flashes stm32f4_stress.elf via STM32_Programmer_CLI (with OpenOCD fallback)
     unless --no-flash.
  4. Runs stm32f4_stress_host over USART6/COM3 (or --port) for --duration seconds.
"""

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
FW_SRC   = os.path.join(HERE, "firmware")
FW_BUILD = os.path.join(HERE, "build-fw")
HOST_SRC = os.path.join(HERE, "host")
HOST_BUILD = os.path.join(HERE, "build-host")

DEVICE_ID = 0x413  # STM32F405/407 (Discovery STM32F407VG)
DEFAULT_PORT = "COM3" if os.name == "nt" else "/dev/ttyUSB0"


def find_programmer():
    env = os.environ.get("STM32_PROGRAMMER_CLI")
    if env and os.path.isfile(env):
        return env
    exe = "STM32_Programmer_CLI.exe" if os.name == "nt" else "STM32_Programmer_CLI"
    on_path = shutil.which(exe)
    if on_path:
        return on_path
    patterns = [
        r"C:\ST\STM32CubeCLT*\STM32CubeProgrammer\bin",
        r"C:\Program Files\STMicroelectronics\STM32Cube\STM32CubeProgrammer\bin",
        r"C:\ST\STM32CubeIDE*\STM32CubeIDE\plugins\*cubeprogrammer.win32*\tools\bin",
        "/opt/st/stm32cubeclt*/STM32CubeProgrammer/bin",
        os.path.expanduser("~/STMicroelectronics/STM32Cube/STM32CubeProgrammer/bin"),
    ]
    for pattern in patterns:
        for d in sorted(glob.glob(pattern), reverse=True):
            cand = os.path.join(d, exe)
            if os.path.isfile(cand):
                return cand
    return None


def find_openocd():
    on_path = shutil.which("openocd.exe" if os.name == "nt" else "openocd")
    if on_path:
        return on_path
    patterns = [
        r"C:\ST\STM32CubeIDE*\STM32CubeIDE\plugins\*openocd*\tools\bin\openocd.exe",
        os.path.expanduser(r"~\.platformio\packages\tool-openocd\bin\openocd.exe"),
    ]
    for pattern in patterns:
        for cand in sorted(glob.glob(pattern), reverse=True):
            if os.path.isfile(cand):
                return cand
    return None


def list_probes(cli):
    out = subprocess.run([cli, "-l", "st-link"], capture_output=True, text=True, errors="replace").stdout
    probes = []
    for block in re.split(r"ST-Link Probe \d+ :", out)[1:]:
        sn = re.search(r"ST-LINK SN\s*:\s*(\S+)", block)
        # [ \t], not \s: an empty name (the Discovery's ST-LINK/V2) must not take the next line
        board = re.search(r"Board Name[ \t]*:[ \t]*([^\r\n]*)", block)
        if sn:
            probes.append((sn.group(1), board.group(1).strip() if board else ""))
    return probes


def target_device_id(cli, sn):
    r = subprocess.run([cli, "-c", "port=SWD", f"sn={sn}", "mode=HOTPLUG"],
                       capture_output=True, text=True, errors="replace", timeout=60)
    m = re.search(r"Device ID\s*:\s*0x([0-9A-Fa-f]+)", r.stdout)
    return int(m.group(1), 16) if m else None


def find_probe(cli, wanted_sn=None):
    probes = list_probes(cli)
    if wanted_sn:
        return wanted_sn if wanted_sn.upper() in [sn.upper() for sn, _ in probes] else None
    matches = [sn for sn, board in probes if board == "" and target_device_id(cli, sn) == DEVICE_ID]
    return matches[0] if len(matches) == 1 else None


def port_present(port):
    try:
        from serial.tools import list_ports
        return any(p.device.upper() == port.upper() for p in list_ports.comports())
    except ImportError:
        return True


def run_cmd(cmd, cwd=None):
    print("+", " ".join(cmd), flush=True)
    r = subprocess.run(cmd, cwd=cwd)
    if r.returncode != 0:
        sys.exit(r.returncode)


def build_firmware(dma=False):
    run_cmd(["cmake", "-S", FW_SRC, "-B", FW_BUILD, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
             "-DSTRESS_UART_DMA=" + ("ON" if dma else "OFF")])
    run_cmd(["cmake", "--build", FW_BUILD])
    elf = os.path.join(FW_BUILD, "stm32f4_stress.elf")
    if not os.path.isfile(elf):
        print(f"ERROR: firmware ELF not found at {elf}", file=sys.stderr)
        sys.exit(1)
    return elf


def build_host():
    run_cmd(["cmake", "-S", HOST_SRC, "-B", HOST_BUILD])
    run_cmd(["cmake", "--build", HOST_BUILD, "--config", "Release"])
    exe = os.path.join(HOST_BUILD, "Release", "stm32f4_stress_host.exe") if os.name == "nt" \
        else os.path.join(HOST_BUILD, "stm32f4_stress_host")
    if not os.path.isfile(exe):
        print(f"ERROR: host binary not found at {exe}", file=sys.stderr)
        sys.exit(1)
    return exe


def flash_elf(cli, sn, elf):
    cmd = [cli, "-c", "port=SWD", f"sn={sn}", "mode=UR", "reset=HWrst",
           "-w", elf, "-v", "-rst"]
    print("+", " ".join(cmd), flush=True)
    r = subprocess.run(cmd)
    if r.returncode == 0:
        return

    openocd = find_openocd()
    if not openocd:
        print("ERROR: STM32_Programmer_CLI flash failed and OpenOCD not found.", file=sys.stderr)
        sys.exit(r.returncode)

    print("STM32_Programmer_CLI flash failed; falling back to OpenOCD...", flush=True)
    elf_posix = elf.replace("\\", "/")
    ocd_cmd = [
        openocd,
        "-f", "interface/stlink.cfg",
        "-c", f"adapter serial {sn}",
        "-f", "target/stm32f4x.cfg",
        "-c", f"program {elf_posix} verify reset exit",
    ]
    run_cmd(ocd_cmd)


def main():
    global FW_BUILD
    ap = argparse.ArgumentParser(description="Build, flash, and run the STM32F4 Discovery stress test.")
    ap.add_argument("--port", default=DEFAULT_PORT, help=f"Serial port (default {DEFAULT_PORT})")
    ap.add_argument("--baud", type=int, default=115200, help="Baud rate (default 115200)")
    ap.add_argument("--duration", type=int, default=30, help="Stress duration in seconds (default 30)")
    ap.add_argument("--publishers", type=int, default=2, help="Host publisher threads (default 2)")
    ap.add_argument("--window", type=int, default=4, help="Initial AIMD window (default 4)")
    ap.add_argument("--max-window", type=int, default=8, help="Max AIMD window (default 8)")
    ap.add_argument("--sn", default=None, help="ST-LINK serial number (auto-detected by default)")
    ap.add_argument("--no-build", action="store_true", help="Skip building firmware and host")
    ap.add_argument("--no-flash", action="store_true", help="Skip flashing firmware")
    ap.add_argument("--dma", action="store_true",
                    help="USART6 by DMA (Stm32UartTransport::CreateDma(), build-fw-dma/) instead of per-byte interrupts")
    ap.add_argument("--check", action="store_true", help="Exit 0 if board and serial port are connected, 2 otherwise")
    args = ap.parse_args()

    cli = find_programmer()
    sn = find_probe(cli, args.sn) if cli else None

    if args.check:
        if sn and port_present(args.port):
            print(f"STM32F4 Discovery detected: ST-LINK SN={sn}, port={args.port}")
            return 0
        print(f"STM32F4 Discovery not ready (ST-LINK={sn}, port {args.port} present={port_present(args.port)})")
        return 2

    if args.dma:
        FW_BUILD = os.path.join(HERE, "build-fw-dma")
    if not args.no_build:
        elf = build_firmware(args.dma)
        host_exe = build_host()
    else:
        elf = os.path.join(FW_BUILD, "stm32f4_stress.elf")
        host_exe = os.path.join(HOST_BUILD, "Release", "stm32f4_stress_host.exe") if os.name == "nt" \
            else os.path.join(HOST_BUILD, "stm32f4_stress_host")

    if not args.no_flash:
        if not cli or not sn:
            print("ERROR: STM32F4 Discovery ST-LINK probe not found (use --sn or --no-flash).", file=sys.stderr)
            return 1
        flash_elf(cli, sn, elf)
        time.sleep(0.5)

    host_cmd = [
        host_exe,
        "--port", args.port,
        "--baud", str(args.baud),
        "--duration", str(args.duration),
        "--publishers", str(args.publishers),
        "--window", str(args.window),
        "--max-window", str(args.max_window),
    ]
    print("+", " ".join(host_cmd), flush=True)
    return subprocess.run(host_cmd).returncode


if __name__ == "__main__":
    sys.exit(main())
