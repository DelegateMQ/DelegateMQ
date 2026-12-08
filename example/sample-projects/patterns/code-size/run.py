"""
Runs both versions of the code-size comparison, then counts their lines.

Each version runs as two processes (receiver, sender) on localhost with
CODE_SIZE_LOSS=1: the sender's first data frame and the receiver's first ACK
are dropped, so the retry and the duplicate filter both have to work. A
version passes when both processes exit 0.

Counted: the files under COUNTED, without blank lines or comments. Not
counted, for either version: Controller.h (the application object both call),
Harness.h and the *_main.cpp files (the test), TestTransport.h (loss
injection), and hand/UdpSocket.h (the Windows/Linux socket shim).

Usage: python run.py [build-dir]      (default: build)
"""

import glob
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))

COUNTED = {
    "DelegateMQ": ["dmq/Messages.h", "dmq/SenderApp.h", "dmq/ReceiverApp.h"],
    "Hand-coded": ["hand/Protocol.h", "hand/Worker.h", "hand/ReliableSender.h",
                   "hand/ReliableReceiver.h", "hand/SenderApp.h", "hand/ReceiverApp.h"],
}

PORTS = {"dmq": (7711, 7712), "hand": (7721, 7722)}   # sender, receiver


def code_lines(path):
    """Lines that aren't blank or comments (// and /* */)."""
    with open(path, encoding="utf-8") as f:
        text = f.read()
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    count = 0
    for line in text.splitlines():
        line = re.sub(r"//.*", "", line).strip()
        if line:
            count += 1
    return count


def find_exe(build_dir, name):
    for pattern in (name, name + ".exe", "*/" + name + ".exe", "*/" + name):
        hits = [p for p in glob.glob(os.path.join(build_dir, pattern)) if os.path.isfile(p)]
        if hits:
            return max(hits, key=os.path.getmtime)
    sys.exit(f"{name} not found under {build_dir}: build first (cmake -B build && cmake --build build)")


def stop(proc):
    """Kill proc if it is still running; return its remaining output."""
    if proc.poll() is None:
        proc.kill()
    out, _ = proc.communicate()
    return out or ""


def run_version(build_dir, prefix):
    sender_port, receiver_port = PORTS[prefix]
    env = dict(os.environ, CODE_SIZE_LOSS="1")
    receiver = subprocess.Popen([find_exe(build_dir, prefix + "_receiver"), str(receiver_port), str(sender_port)],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
    ready = False
    for line in receiver.stdout:
        print(f"  [{prefix} receiver] {line.rstrip()}")
        if "receiver ready" in line:
            ready = True
            break
        if line.startswith("FAIL"):
            break
    if not ready:
        receiver_out = stop(receiver)
        for line in receiver_out.splitlines():
            print(f"  [{prefix} receiver] {line}")
        return False
    sender = subprocess.Popen([find_exe(build_dir, prefix + "_sender"), str(sender_port), str(receiver_port)],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
    sender_out = receiver_out = None
    try:
        sender_out, _ = sender.communicate(timeout=60)
        receiver_out, _ = receiver.communicate(timeout=60)
    except subprocess.TimeoutExpired:
        # Stop only what hasn't finished: a second communicate() on a process
        # already read to the end raises ValueError (closed pipe)
        if sender_out is None:
            sender_out = stop(sender)
        if receiver_out is None:
            receiver_out = stop(receiver)
        print(f"  [{prefix}] timed out")
    for line in receiver_out.splitlines():
        print(f"  [{prefix} receiver] {line}")
    for line in sender_out.splitlines():
        print(f"  [{prefix} sender]   {line}")
    return receiver.returncode == 0 and sender.returncode == 0


def main():
    build_dir = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "build"))
    ok = True
    for prefix, label in (("dmq", "DelegateMQ"), ("hand", "Hand-coded")):
        print(f"{label}:")
        passed = run_version(build_dir, prefix)
        print(f"  {'PASSED' if passed else 'FAILED'}\n")
        ok = ok and passed

    totals = {}
    for label, files in COUNTED.items():
        print(f"{label}:")
        total = 0
        for rel in files:
            n = code_lines(os.path.join(HERE, rel))
            total += n
            print(f"  {rel:28} {n:4}")
        print(f"  {'total':28} {total:4}\n")
        totals[label] = total
    ratio = totals["Hand-coded"] / totals["DelegateMQ"]
    print(f"Hand-coded / DelegateMQ: {ratio:.1f}x")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
