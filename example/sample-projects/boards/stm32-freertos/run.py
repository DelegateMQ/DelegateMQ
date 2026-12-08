#!/usr/bin/env python3
"""Test the STM32F4 Discovery: its DelegateMQ tests, then the network demo.

    python run.py --tests-elf <SIMPLE .elf> --network-elf <NETWORK .elf> --client <delegate_client_app>
    python run.py --check         exit 0 if the board and its serial port are
                                  connected, 2 if not

Two firmware builds of server/ (its CMakeLists.txt, STM32_TEST_MODE):
1. SIMPLE: the self-checking tests (Src/simple_tests.cpp). Their printf also
   goes out on USART6, and they must print ALL TESTS PASSED.
2. NETWORK: the board streams sensor and actuator data to the PC client
   (client/), which runs for 30 s; data from the board must arrive.

Wiring: USART6 (PC6 TX, PC7 RX, 115200 8N1) to the PC, where the client opens
COM3 (common/NetworkMgr.cpp). On the PC used for this sample a USB-UART adapter
on COM3 is wired to PC6/PC7; the README's STM32F4DIS-BB base board with an
RS-232 cable works the same way.

The Discovery's ST-LINK/V2 reports no board name, so the probe is found by its
target instead: device ID 0x413 (STM32F405/407). With other ST-LINKs connected
(e.g. a NUCLEO-H755ZI-Q's), only this board is ever flashed. --sn picks a probe
by hand.

Exit status: 0 if both passed, 1 otherwise (--check: 0 connected, 2 not).

Needs STM32_Programmer_CLI (STM32CubeProgrammer, STM32CubeCLT or STM32CubeIDE)
and pyserial.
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
DEVICE_ID = 0x413           # STM32F405/407 (the Discovery's STM32F407VG)
SERIAL_PORT = "COM3" if os.name == "nt" else "/dev/ttyUSB0"   # the client's port (NetworkMgr.cpp)
CLIENT_TIMEOUT = 90         # the client runs 30 s, then exits
TESTS_TIMEOUT = 30          # the simple tests take a few seconds
TESTS_PASSED = "ALL TESTS PASSED"
TESTS_FAILED = "TESTS FAILED"
STM32_MARK = "[STM32]"      # the client prints this for data that came from the board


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
    return None


def list_probes(cli):
    """Connected ST-LINKs as (serial number, board name)."""
    out = subprocess.run([cli, "-l", "st-link"], capture_output=True, text=True).stdout
    probes = []
    for block in re.split(r"ST-Link Probe \d+ :", out)[1:]:
        sn = re.search(r"ST-LINK SN\s*:\s*(\S+)", block)
        # [ \t], not \s: an empty name (the Discovery's ST-LINK/V2) must not take the next line
        board = re.search(r"Board Name[ \t]*:[ \t]*([^\r\n]*)", block)
        if sn:
            probes.append((sn.group(1), board.group(1).strip() if board else ""))
    return probes


def target_device_id(cli, sn):
    """The device ID of the chip behind a probe, read without resetting it
    (hot plug), or None if nothing answers."""
    r = subprocess.run([cli, "-c", "port=SWD", f"sn={sn}", "mode=HOTPLUG"],
                       capture_output=True, text=True, timeout=60)
    m = re.search(r"Device ID\s*:\s*0x([0-9A-Fa-f]+)", r.stdout)
    return int(m.group(1), 16) if m else None


def find_probe(cli, wanted_sn=None):
    """The serial number of the Discovery's ST-LINK, or None. A probe that
    names a board (the Nucleo ST-LINK/V3s do) is another board: not touched."""
    probes = list_probes(cli)
    if wanted_sn:
        return wanted_sn if wanted_sn.upper() in [sn.upper() for sn, _ in probes] else None
    matches = [sn for sn, board in probes if board == "" and target_device_id(cli, sn) == DEVICE_ID]
    return matches[0] if len(matches) == 1 else None


def port_present(port):
    from serial.tools import list_ports
    return any(p.device.upper() == port.upper() for p in list_ports.comports())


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


def flash(cli, sn, elf):
    check_atomic_shared_ptr(elf)
    print(f"Flashing {elf}", flush=True)
    r = subprocess.run([cli, "-c", "port=SWD", f"sn={sn}", "mode=UR", "-w", elf, "-v", "-hardRst"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stdout[-3000:])
        sys.exit(f"STM32_Programmer_CLI failed ({r.returncode})")


def run_tests(cli, sn, elf):
    """Phase 1: the self-checking tests (STM32_TEST_MODE=SIMPLE), whose
    printf also goes out on USART6. Reset after flashing, so the console shows
    one whole run from the start."""
    import serial   # pyserial
    flash(cli, sn, elf)
    console = serial.Serial(SERIAL_PORT, 115200, timeout=0.2)
    console.reset_input_buffer()
    subprocess.run([cli, "-c", "port=SWD", f"sn={sn}", "mode=UR", "-hardRst"], capture_output=True)
    text = ""
    end = time.time() + TESTS_TIMEOUT
    while time.time() < end and TESTS_PASSED not in text and TESTS_FAILED not in text:
        text += console.read(256).decode("ascii", "replace")
    time.sleep(0.5)
    text += console.read(4096).decode("ascii", "replace")
    console.close()
    print(text)
    return TESTS_PASSED in text and TESTS_FAILED not in text


def run_network(cli, sn, elf, client):
    """Phase 2: the network demo (STM32_TEST_MODE=NETWORK) with the PC client:
    data from the board must arrive."""
    flash(cli, sn, elf)
    time.sleep(2)       # the firmware starts its scheduler and the UART link
    print(f"Running {os.path.basename(client)} on {SERIAL_PORT} (30 s)", flush=True)
    try:
        c = subprocess.run([client], cwd=os.path.dirname(client), capture_output=True,
                           text=True, errors="replace", timeout=CLIENT_TIMEOUT)
        output, code = c.stdout + c.stderr, c.returncode
    except subprocess.TimeoutExpired as e:
        output, code = (e.stdout if isinstance(e.stdout, str) else "") or "", -1
    print(output)
    from_board = output.count(STM32_MARK)
    print(f"{from_board} lines of data from the board")
    return code == 0 and from_board > 0 and "Start() failed" not in output


def main():
    try:
        sys.stdout.reconfigure(errors="replace")
    except AttributeError:
        pass
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tests-elf", default=os.path.join(HERE, "server", "build", "stm32_freertos_server.elf"),
                    help="firmware built with STM32_TEST_MODE=SIMPLE")
    ap.add_argument("--network-elf", default=os.path.join(HERE, "server", "build-network", "stm32_freertos_server.elf"),
                    help="firmware built with STM32_TEST_MODE=NETWORK")
    ap.add_argument("--client", help="the PC client executable (delegate_client_app)")
    ap.add_argument("--sn", help="ST-LINK serial number (default: the probe whose target is an STM32F407)")
    ap.add_argument("--check", action="store_true", help="only report whether the board is connected")
    args = ap.parse_args()

    cli = find_programmer()
    if not cli:
        print("STM32_Programmer_CLI not found")
        return 2 if args.check else 1
    sn = find_probe(cli, args.sn)
    connected = sn is not None and port_present(SERIAL_PORT)
    if args.check:
        print(f"STM32F4 Discovery {'connected' if connected else 'not connected'}"
              + ("" if sn is None else f" (ST-LINK {sn}, {SERIAL_PORT} {'present' if port_present(SERIAL_PORT) else 'missing'})"))
        return 0 if connected else 2
    if sn is None:
        sys.exit("No ST-LINK with an STM32F407 behind it (pass --sn)")
    if not port_present(SERIAL_PORT):
        sys.exit(f"{SERIAL_PORT} (wired to the board's USART6) not found")
    for path, what in ((args.tests_elf, "--tests-elf"), (args.network_elf, "--network-elf")):
        if not os.path.isfile(path):
            sys.exit(f"{what}: {path} not found (build server/, see its CMakeLists.txt)")
    if not args.client or not os.path.isfile(args.client):
        sys.exit("--client: the PC client executable (build client/ first)")

    print(f"ST-LINK {sn}")
    print("\n=== Tests ===")
    tests_ok = run_tests(cli, sn, args.tests_elf)
    print("\n=== Network demo ===")
    network_ok = tests_ok and run_network(cli, sn, args.network_elf, args.client)
    ok = tests_ok and network_ok
    print(f"\ntests {'passed' if tests_ok else 'FAILED'}; network demo "
          f"{'passed' if network_ok else ('FAILED' if tests_ok else 'not run')}")
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
