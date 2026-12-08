#!/usr/bin/env python3
"""Flash the NUCLEO-H755ZI-Q stress firmware (M7 + M4), wait for DHCP IP on the
ST-LINK VCP console, and run the Windows/Linux host comms stress test.

Examples:
    python run.py                         # flash both cores, run 30s stress test
    python run.py --duration 60           # run 60s stress test
    python run.py --no-flash              # skip flashing, run against current firmware
    python run.py --board 192.168.0.69 --no-flash  # skip UART discovery too
"""

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ST_VID = 0x0483
BOARD_NAME = "NUCLEO-H755ZI-Q"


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
        "/opt/st/stm32cubeide*/plugins/*cubeprogrammer.linux*/tools/bin",
    ]
    for pattern in patterns:
        for d in sorted(glob.glob(pattern), reverse=True):
            candidate = os.path.join(d, exe)
            if os.path.isfile(candidate):
                return candidate
    sys.exit("STM32_Programmer_CLI not found; set STM32_PROGRAMMER_CLI")


def list_probes(cli):
    out = subprocess.run([cli, "-l", "st-link"], capture_output=True, text=True).stdout
    probes = []
    for block in re.split(r"ST-Link Probe \d+ :", out)[1:]:
        sn = re.search(r"ST-LINK SN\s*:\s*(\S+)", block)
        # [ \t], not \s: an empty name (the Discovery's ST-LINK/V2) must not take the next line
        board = re.search(r"Board Name[ \t]*:[ \t]*([^\r\n]*)", block)
        if sn:
            name = board.group(1).strip() if board else ""
            probes.append((sn.group(1), "" if name in ("--", "N/A") else name))
    return probes


def find_probe(cli, wanted_sn=None):
    probes = list_probes(cli)
    if not probes:
        sys.exit("No ST-LINK found")
    if wanted_sn:
        if wanted_sn.upper() not in [sn.upper() for sn, _ in probes]:
            sys.exit(f"No ST-LINK with serial {wanted_sn}; found: {probes}")
        return wanted_sn
    matches = [sn for sn, board in probes if board == BOARD_NAME]
    if len(matches) == 1:
        return matches[0]
    sys.exit(f"No ST-LINK named {BOARD_NAME} (or more than one): pass --sn. Found: {probes}")


def find_vcp(probe_sn):
    from serial.tools import list_ports
    ports = [p for p in list_ports.comports() if p.vid == ST_VID]
    same = [p for p in ports if (p.serial_number or "").upper() == probe_sn.upper()]
    if same:
        return same[0].device
    if len(ports) == 1:
        return ports[0].device
    sys.exit("No virtual COM port for this ST-LINK found; pass --port")


def find_host_exe(host_build_dir):
    exe = "h755_stress_host.exe" if os.name == "nt" else "h755_stress_host"
    candidates = [
        os.path.join(host_build_dir, "Release", exe),
        os.path.join(host_build_dir, "Debug", exe),
        os.path.join(host_build_dir, exe),
    ]
    for c in candidates:
        if os.path.isfile(c):
            return c
    sys.exit(f"{exe} not found under {host_build_dir}; build host first.")


def find_arm_nm():
    exe = "arm-none-eabi-nm.exe" if os.name == "nt" else "arm-none-eabi-nm"
    on_path = shutil.which(exe)
    if on_path:
        return on_path
    patterns = [
        r"C:\ST\STM32CubeIDE*\STM32CubeIDE\plugins\*gnu-tools-for-stm32*\tools\bin",
        r"C:\Program Files (x86)\Arm GNU Toolchain*\*\bin",
        os.path.expanduser("~/.platformio/packages/toolchain-gccarmnoneeabi/bin"),
        "/opt/st/stm32cubeide*/plugins/*gnu-tools-for-stm32*/tools/bin",
    ]
    for pattern in patterns:
        for d in sorted(glob.glob(pattern), reverse=True):
            candidate = os.path.join(d, exe)
            if os.path.isfile(candidate):
                return candidate
    return None


def check_atomic_shared_ptr(elf):
    """Fail if any C++ TU in the linked ELF used non-atomic _Lock_policy)0."""
    nm = find_arm_nm()
    if not nm:
        print(f"Warning: arm-none-eabi-nm not found; skipping _Lock_policy)0 check on {elf}")
        return
    res = subprocess.run([nm, "-C", elf], capture_output=True, text=True, errors="replace")
    if res.returncode != 0:
        sys.exit(f"{nm} -C {elf} failed ({res.returncode}): {res.stderr}")
    bad = [line for line in res.stdout.splitlines() if "_Lock_policy)0" in line]
    if bad:
        sample = "\n  ".join(bad[:5])
        sys.exit(
            f"ELF {elf} contains {len(bad)} non-atomic std::shared_ptr (_Lock_policy)0) symbols.\n"
            f"Ensure -D__GTHREADS=1 and DelegateMQ's <sys/single_threaded.h> apply to every C++ file:\n  {sample}"
        )


def find_openocd():
    home = os.path.expanduser("~")
    exe = "openocd.exe" if os.name == "nt" else "openocd"
    base = os.path.join(home, ".platformio", "packages", "tool-openocd")
    ocd = os.path.join(base, "bin", exe)
    scripts = os.path.join(base, "openocd", "scripts")
    if os.path.isfile(ocd) and os.path.isdir(scripts):
        return ocd, scripts
    on_path = shutil.which(exe)
    if on_path:
        return on_path, None
    return None, None


def flash_board(cli, probe_sn, cm7, cm4):
    cmd = [cli, "-c", "port=SWD", f"sn={probe_sn}", "mode=UR",
           "-w", cm7, "-v", "-w", cm4, "-v", "-hardRst"]
    print("+", " ".join(cmd))
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode == 0:
        return
    print(res.stdout[-1500:])
    print(res.stderr[-1500:])

    # Fallback: OpenOCD works even if STM32_Programmer_CLI hits a post-OpenOCD erase failure
    ocd, scripts = find_openocd()
    if not ocd:
        sys.exit(f"STM32_Programmer_CLI failed ({res.returncode}) and OpenOCD fallback not found")
    print("STM32_Programmer_CLI failed; retrying with OpenOCD...")
    cm7_posix = cm7.replace("\\", "/")
    cm4_posix = cm4.replace("\\", "/")
    ocd_cmd = [ocd]
    if scripts:
        ocd_cmd += ["-s", scripts]
    ocd_cmd += [
        "-c", f"adapter serial {probe_sn}",
        "-f", "board/st_nucleo_h745zi.cfg",
        "-c", f"program {cm7_posix} verify",
        "-c", f"program {cm4_posix} verify reset exit",
    ]
    print("+", " ".join(ocd_cmd))
    res2 = subprocess.run(ocd_cmd)
    if res2.returncode != 0:
        sys.exit(f"OpenOCD flash failed ({res2.returncode})")


def main():
    try:
        sys.stdout.reconfigure(errors="replace")
    except AttributeError:
        pass

    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--fw-dir", default=os.path.join(HERE, "build-fw"))
    ap.add_argument("--host-dir", default=os.path.join(HERE, "build-host"))
    ap.add_argument("--no-flash", action="store_true", help="do not flash firmware")
    ap.add_argument("--board", help="board IP (if omitted, read from UART banner)")
    ap.add_argument("--port", help="ST-LINK VCP COM port")
    ap.add_argument("--sn", help="ST-LINK serial number")
    ap.add_argument("--duration", type=int, default=30, help="stress test duration in seconds")
    ap.add_argument("--threads", type=int, default=2, help="host publisher threads")
    ap.add_argument("--window", type=int, default=8, help="initial in-flight window")
    ap.add_argument("--max-window", type=int, default=24, help="max AIMD window")
    ap.add_argument("--fixed-window", action="store_true", help="disable AIMD auto-window")
    ap.add_argument("--local-ip", help="override host IPv4 address")
    args = ap.parse_args()

    host_exe = find_host_exe(args.host_dir)

    board_ip = args.board
    console = None
    stop_uart = threading.Event()
    uart_thread = None

    if not args.no_flash or not board_ip:
        import serial
        cli = find_programmer()
        probe_sn = find_probe(cli, args.sn)
        vcp = args.port or find_vcp(probe_sn)
        print(f"ST-LINK {probe_sn} | Console {vcp}")
        console = serial.Serial(vcp, 115200, timeout=0.2)

        if not args.no_flash:
            cm7 = os.path.join(args.fw_dir, "h755_stress_cm7.elf")
            cm4 = os.path.join(args.fw_dir, "h755_stress_cm4.elf")
            for img in (cm7, cm4):
                if not os.path.isfile(img):
                    sys.exit(f"{img} not found; build firmware first.")
                check_atomic_shared_ptr(img)
            console.reset_input_buffer()
            flash_board(cli, probe_sn, cm7, cm4)

        ready_event = threading.Event()
        discovered = {"ip": board_ip}

        def uart_reader():
            buf = b""
            while not stop_uart.is_set():
                chunk = console.read(256)
                for b in chunk:
                    if b == 10:  # \n
                        line = buf.decode("ascii", "replace").rstrip("\r")
                        buf = b""
                        if line:
                            print(f"[BOARD] {line}", flush=True)
                            m = re.search(r"H755 STRESS READY IP=(\d+\.\d+\.\d+\.\d+)", line)
                            if m and m.group(1) != "0.0.0.0":
                                discovered["ip"] = m.group(1)
                                ready_event.set()
                    else:
                        buf += bytes([b])

        uart_thread = threading.Thread(target=uart_reader, daemon=True)
        uart_thread.start()

        if not args.no_flash:
            print("Waiting for H755 Ethernet DHCP and M4 attach...")
            if not ready_event.wait(timeout=25.0):
                stop_uart.set()
                console.close()
                sys.exit("Timed out waiting for H755 STRESS READY banner")
            board_ip = discovered["ip"]
        elif not board_ip:
            sys.exit("Pass --board <ip> when using --no-flash without reset")

    host_cmd = [
        host_exe,
        "--board", board_ip,
        "--duration", str(args.duration),
        "--threads", str(args.threads),
        "--window", str(args.window),
        "--max-window", str(args.max_window),
    ]
    if args.fixed_window:
        host_cmd.append("--fixed-window")
    if args.local_ip:
        host_cmd += ["--local-ip", args.local_ip]

    print("\n+", " ".join(host_cmd), flush=True)
    rc = subprocess.run(host_cmd).returncode

    # Drain any trailing board output briefly
    if console:
        time.sleep(0.5)
        stop_uart.set()
        if uart_thread:
            uart_thread.join(timeout=1.0)
        console.close()

    return rc


if __name__ == "__main__":
    sys.exit(main())
