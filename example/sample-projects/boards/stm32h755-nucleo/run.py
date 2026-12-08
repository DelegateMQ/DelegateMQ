#!/usr/bin/env python3
"""Flash both cores of the NUCLEO-H755ZI-Q and check the run.

    python run.py                 flash build/h755_cm7.elf and build/h755_cm4.elf,
                                  reset, print the console until the suite ends
    python run.py --no-flash      reset and read only
    python run.py --port COM7     console port (default: the ST-LINK's VCP)
    python run.py --sn <serial>   ST-LINK to use (default: the one whose board
                                  name is NUCLEO-H755ZI-Q, so another board's
                                  ST-LINK on the same PC is never flashed)
    python run.py --check         exit 0 if the board is connected, 2 if not

Exit status: the suite's (0 = all tests passed), 1 for no result in time
(--check: 0 connected, 2 not).

Needs STM32_Programmer_CLI (STM32CubeProgrammer, STM32CubeCLT or STM32CubeIDE:
found on the PATH, in their default install folders, or through
STM32_PROGRAMMER_CLI) and pyserial (pip install pyserial; PlatformIO's Python
has it).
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
ST_VID = 0x0483
BANNER = "NUCLEO-H755ZI-Q:"    # start of BspName(), printed first at startup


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
    sys.exit("STM32_Programmer_CLI not found: install STM32CubeProgrammer or "
             "STM32CubeCLT, or set STM32_PROGRAMMER_CLI")


BOARD_NAME = "NUCLEO-H755ZI-Q"     # the ST-LINK V3's reported board name


def list_probes(cli):
    """Connected ST-LINKs as (serial number, board name); the name is empty for
    a probe that doesn't report one (e.g. an external ST-LINK dongle)."""
    out = subprocess.run([cli, "-l", "st-link"], capture_output=True, text=True, errors="replace").stdout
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
    """Serial number of this board's ST-LINK. With several probes connected
    (e.g. a Discovery's ST-LINK as well), a bare port=SWD takes probe 0, which
    may be the wrong board: pick the one whose board name matches, or --sn.
    A probe that names another board is never chosen by default."""
    probes = list_probes(cli)
    if not probes:
        sys.exit("No ST-LINK found")
    if wanted_sn:
        if wanted_sn.upper() not in [sn.upper() for sn, _ in probes]:
            sys.exit(f"No ST-LINK with serial number {wanted_sn}; found: {probes}")
        return wanted_sn
    matches = [sn for sn, board in probes if board == BOARD_NAME]
    if len(matches) == 1:
        return matches[0]
    # No fallback to a lone probe: a Discovery's ST-LINK/V2 reports no board
    # name at all, so "the only probe" could be another board. An external
    # ST-LINK wired to this board is named with --sn.
    sys.exit(f"No ST-LINK named {BOARD_NAME} (or more than one): pass --sn. "
             f"Found: {probes}")


PROBE_SN = None     # set in main(); every programmer() call targets this probe


def programmer(cli, *args):
    cmd = [cli, "-c", "port=SWD", f"sn={PROBE_SN}", "mode=UR", *args]
    print("+", " ".join(cmd))
    result = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    if result.returncode != 0:
        print(result.stdout[-3000:])
        print(result.stderr[-3000:])
        sys.exit(f"STM32_Programmer_CLI failed ({result.returncode})")
    return result.stdout


def find_openocd():
    home = os.path.expanduser("~")
    exe = "openocd.exe" if os.name == "nt" else "openocd"
    base = os.path.join(home, ".platformio", "packages", "tool-openocd")
    ocd = os.path.join(base, "bin", exe)
    scripts = os.path.join(base, "openocd", "scripts")
    if os.path.isfile(ocd) and os.path.isdir(scripts):
        return ocd, scripts
    for pattern in (
        r"C:\ST\STM32CubeIDE*\STM32CubeIDE\plugins\*openocd*\tools\bin\openocd.exe",
        "/opt/st/stm32cubeide*/plugins/*openocd*/tools/bin/openocd",
    ):
        for cand in sorted(glob.glob(pattern), reverse=True):
            if os.path.isfile(cand):
                scr = os.path.normpath(os.path.join(os.path.dirname(cand), "..", "share", "openocd", "scripts"))
                return cand, scr if os.path.isdir(scr) else None
    on_path = shutil.which(exe)
    if on_path:
        return on_path, None
    return None, None


def flash_images(cli, cm7, cm4):
    cmd = [cli, "-c", "port=SWD", f"sn={PROBE_SN}", "mode=UR",
           "-w", cm7, "-v", "-w", cm4, "-v", "-hardRst"]
    print("+", " ".join(cmd))
    res = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    if res.returncode == 0:
        return
    print(res.stdout[-3000:])
    print(res.stderr[-3000:])

    # STM32_Programmer_CLI can fail sector erase on H755 Bank 1 when a prior
    # session left dual-core debug active; OpenOCD recovers cleanly.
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
        "-c", f"adapter serial {PROBE_SN}",
        "-f", "board/st_nucleo_h745zi.cfg",
        "-c", f"program {cm7_posix} verify",
        "-c", f"program {cm4_posix} verify reset exit",
    ]
    print("+", " ".join(ocd_cmd))
    res2 = subprocess.run(ocd_cmd)
    if res2.returncode != 0:
        sys.exit(f"OpenOCD flash failed ({res2.returncode})")


def check_boot_option_bytes(cli):
    """Both cores must boot (BCM7 = BCM4 = 1, as shipped): the Cortex-M7 waits
    for the Cortex-M4 to stop, then releases it."""
    out = programmer(cli, "-ob", "displ")
    for name in ("BCM7", "BCM4"):
        m = re.search(rf"\b{name}\s*:\s*0x([0-9A-Fa-f]+)", out)
        if m and int(m.group(1), 16) != 1:
            sys.exit(f"Option byte {name} is 0: this sample needs both cores to boot. "
                     f"Set it with: STM32_Programmer_CLI -c port=SWD sn={PROBE_SN} -ob {name}=1")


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


def find_vcp(probe_sn):
    """The virtual COM port of the same ST-LINK: its USB serial number is the
    probe's."""
    from serial.tools import list_ports
    ports = [p for p in list_ports.comports() if p.vid == ST_VID]
    same = [p for p in ports if (p.serial_number or "").upper() == probe_sn.upper()]
    if same:
        return same[0].device
    if len(ports) == 1:
        return ports[0].device
    sys.exit("No virtual COM port for this ST-LINK found; pass --port")


def main():
    # A garbled byte on the console (e.g. around a reset) mustn't crash the
    # print on a Windows console's code page
    try:
        sys.stdout.reconfigure(errors="replace")
    except AttributeError:
        pass
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build-dir", default=os.path.join(HERE, "build"))
    ap.add_argument("--port", help="console port (default: the ST-LINK VCP)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--timeout", type=float, default=180.0, help="seconds to wait for the result")
    ap.add_argument("--no-flash", action="store_true", help="reset and read only")
    ap.add_argument("--sn", help="ST-LINK serial number (default: the probe named " + BOARD_NAME + ")")
    ap.add_argument("--check", action="store_true",
                    help="only report whether the board is connected (exit 0) or not (exit 2); "
                         "used by scripts/05_run_samples.py")
    args = ap.parse_args()

    global PROBE_SN
    cli = find_programmer()
    if args.check:
        connected = any(board == BOARD_NAME for _, board in list_probes(cli))
        print(f"{BOARD_NAME} {'connected' if connected else 'not connected'}")
        return 0 if connected else 2

    import serial   # pyserial
    PROBE_SN = find_probe(cli, args.sn)
    print(f"ST-LINK {PROBE_SN}")
    port = args.port or find_vcp(PROBE_SN)
    console = serial.Serial(port, args.baud, timeout=0.2)
    print(f"Console on {port} at {args.baud}")

    check_boot_option_bytes(cli)
    # The old firmware runs again after each programmer session: drop its
    # output just before the reset, and (below) trust only lines that come
    # after the new run's startup banner
    if args.no_flash:
        console.reset_input_buffer()
        programmer(cli, "-hardRst")
    else:
        images = [os.path.join(args.build_dir, f"h755_{core}.elf") for core in ("cm7", "cm4")]
        for image in images:
            if not os.path.isfile(image):
                sys.exit(f"{image} not found: build first (cmake --build build)")
            check_atomic_shared_ptr(image)
        console.reset_input_buffer()
        flash_images(cli, images[0], images[1])

    status = None
    started = False     # seen this run's banner (BspName())
    line = b""
    end = time.time() + args.timeout
    while time.time() < end and status is None:
        for ch in console.read(256):
            ch = bytes([ch])
            if ch == b"\n":
                text = line.decode("ascii", "replace").rstrip("\r")
                print(text, flush=True)
                if text.startswith(BANNER):
                    started = True
                m = re.match(r"BSP EXIT (-?\d+)", text)
                if m and started:
                    status = int(m.group(1))
                line = b""
            else:
                line += ch
    console.close()

    if status is None:
        print(f"\nNo result within {args.timeout:.0f} s")
        return 1
    print("\nPASS" if status == 0 else f"\nFAIL (status {status})")
    return status


if __name__ == "__main__":
    sys.exit(main())
