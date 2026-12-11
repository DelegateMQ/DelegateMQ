#!/usr/bin/env python3
"""Is the change under review RTOS-critical? Then it gets the stronger review model.

  python scripts/review_model.py [<base>...<commit>]   prints "critical: <files>" or "usual"
  review_model.py --hook                               PreToolUse hook on Claude Code's Agent tool

CRITICAL is the one list of what counts (skill dmq-review, "Models"): code where a missed bug
compiles fine on the desktop and faults, deadlocks or corrupts memory on an MCU (OS ports, ISR
paths, timers, allocators, the configuration headers), and the review tooling itself, where a
missed bug weakens the read-only guarantee. The review skills call this script to pick the
model (agy: gemini-4-neon-xhigh, Claude: opus).

As a hook it stops a dmq-reviewer subagent from starting on a smaller model when the change it
will review is critical: the range named in its prompt (`<base>...<id>`), or with none, the
change since the upstream (committed, staged, unstaged and untracked): the agent calls it
again with model "opus". When the person named another model, the agent writes "model: the
person's choice" in the prompt and the hook lets it through. Any error of its own lets the call
through: this picks a model, it is not a safety gate.
"""
from __future__ import annotations

import fnmatch
import json
import os
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from review_snapshot import default_base  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

LIB = "src/delegate-mq/"
CRITICAL = (
    LIB + "port/os/*", LIB + "port/fault/*",
    LIB + "extras/allocator/*",
    LIB + "extras/util/Timer*", LIB + "extras/util/OneShotTimer.h",
    LIB + "extras/util/IsrDelegate.h", LIB + "extras/util/SpscRing.h",
    LIB + "extras/util/TickSupervisor.h", LIB + "extras/util/ThreadMonitor*",
    LIB + "delegate/DelegateOpt.h", LIB + "delegate/DelegateSelect.h",
    LIB + "delegate/DelegateMQConfig_*.h", LIB + "delegate/AtomicTraits.h",
    LIB + "delegate/LockedAtomic.h", LIB + "delegate/Immortal.h",
    LIB + "delegate/Semaphore.h", LIB + "delegate/IThread.h",
    "scripts/review_*.py", "scripts/agent_check.py",
    ".claude/settings.json", ".agents/hooks.json", ".claude/agents/*.md",
    ".claude/skills/*/review-settings.json", ".agents/skills/*/review-settings.json",
    ".claude/skills/*-review/SKILL.md", ".agents/skills/*-review/SKILL.md",
)
# A range in a reviewer's prompt: <base>...<id> or <base>..<id>.
RANGE = re.compile(r"(?<![\w./~-])([\w~][\w./~-]*?\.\.\.?[\w~][\w./~-]*)")
REVIEWERS = ("dmq-reviewer",)
CHOSEN = "model: the person's choice"


def critical(paths):
    return sorted(p for p in paths if any(fnmatch.fnmatch(p, pat) for pat in CRITICAL))


def _git(*args):
    # From the repository root, so paths match CRITICAL wherever this was started.
    return subprocess.run(["git", *args], cwd=ROOT, capture_output=True, text=True, check=True,
                          encoding="utf-8", errors="replace").stdout.splitlines()


def changed(spec=None):
    """Files changed by a range, or by the working tree against the upstream (untracked too)."""
    if spec:
        if spec.startswith("-"):
            raise ValueError(f"not a range: {spec}")
        return _git("diff", "--name-only", "--end-of-options", spec)
    try:
        files = set(_git("diff", "--name-only", default_base() + "...HEAD"))
    except (subprocess.CalledProcessError, RuntimeError):
        files = set()
    files |= set(_git("diff", "--name-only", "HEAD"))
    files |= set(_git("ls-files", "--others", "--exclude-standard"))
    return sorted(files)


def hook():
    try:
        call = json.load(sys.stdin).get("tool_input", {})
        if call.get("subagent_type") not in REVIEWERS or call.get("model") == "opus":
            return 0
        prompt = call.get("prompt", "")
        if CHOSEN in prompt:
            return 0
        files = None
        for spec in RANGE.findall(prompt):
            try:
                files = critical(changed(spec.rstrip(".")))
                break
            except (subprocess.CalledProcessError, ValueError):
                continue        # not a range git knows: try the next, else the working tree
        if files is None:
            files = critical(changed())
    except Exception:  # picks a model, never blocks on its own failure
        return 0
    if not files:
        return 0
    print("scripts/review_model.py: this change is critical (" + ", ".join(files[:5])
          + (", ..." if len(files) > 5 else "") + "): start dmq-reviewer again with model "
          "\"opus\" (skill dmq-review, \"Models\"). If the person named another model, keep it "
          f"and write \"{CHOSEN}\" in the prompt.", file=sys.stderr)
    return 2


def main(argv):
    if "--hook" in argv:
        return hook()
    try:
        files = critical(changed(argv[0] if argv else None))
    except subprocess.CalledProcessError as e:
        print(f"review_model: {' '.join(e.cmd)} failed: {e.stderr.strip()}", file=sys.stderr)
        return 1
    except ValueError as e:
        print(f"review_model: {e}", file=sys.stderr)
        return 1
    print("critical: " + " ".join(files) if files else "usual")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
