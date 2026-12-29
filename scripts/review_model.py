#!/usr/bin/env python3
"""Is the change under review RTOS-critical? Then it gets the stronger review model.

  python scripts/review_model.py [<base>...<commit>]   prints the role and its models:
      critical: claude=<model> agy=<model>
      files: <the critical files>
    or
      usual: claude=<model> agy=<model>
  review_model.py --role <usual|critical|runner>       that role's line, without looking at git
                                                       (the critical model for a usual change: a
                                                       deeper review, the quota fallback, a plan)
  review_model.py --check-agy                          are the agy names still in `agy models`?
  review_model.py --hook                               PreToolUse hook on Claude Code's Agent tool

CRITICAL is the one list of what counts (skill dmq-review, "Models"): code where a missed bug
compiles fine on the desktop and faults, deadlocks or corrupts memory on an MCU (OS ports, ISR
paths, timers, allocators, the configuration headers), and the review tooling itself, where a
missed bug weakens the read-only guarantee. The review skills call this script to pick the
model. Model names live only in review_models.json (role -> model per vendor), so a new model
is a one-line change there.

As a hook it stops a dmq-reviewer subagent from starting on a smaller model when the change it
will review is critical: the range named in its prompt (`<base>...<id>`), or with none, the
change since the upstream (committed, staged, unstaged and untracked): the agent calls it
again with the critical Claude model. When the person named another model, the agent writes
"model: the person's choice" in the prompt and the hook lets it through. Any error of its own lets the call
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
from review_quota import find_agy  # noqa: E402
from review_snapshot import default_base  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MODELS_FILE = os.path.join(ROOT, "scripts", "review_models.json")


ROLES = ("usual", "critical", "runner")


def models():
    """review_models.json without its comment: {vendor: {role: model}}. ValueError (or OSError)
    when the file is missing or not shaped like that."""
    with open(MODELS_FILE, encoding="utf-8") as f:
        table = {k: v for k, v in json.load(f).items() if not k.startswith("_")}
    for vendor in ("claude", "agy"):
        roles = table.get(vendor)
        if not isinstance(roles, dict) or not roles or not all(
                isinstance(m, str) and m.strip() for m in roles.values()):
            raise ValueError(f"{MODELS_FILE}: \"{vendor}\" must map roles to model names")
    for role in ("usual", "critical"):
        if any(role not in table[v] for v in ("claude", "agy")):
            raise ValueError(f"{MODELS_FILE}: every vendor needs a \"{role}\" model")
    return table


def role_line(role):
    if role not in ROLES:
        raise ValueError(f"unknown role {role!r}: one of {', '.join(ROLES)}")
    return f"{role}: " + " ".join(f"{vendor}={roles[role]}" for vendor, roles in models().items()
                                  if role in roles)


def listed_models(text):
    """The ids in `agy models` output: one model per line, the id before a tab."""
    ids = (line.split("\t")[0].strip() for line in text.splitlines() if "\t" in line)
    return {i for i in ids if i}


def check_agy():
    """Compare the agy names in the table with `agy models`. Exit 1 only when one is stale."""
    exe, why = find_agy()
    if exe is None:
        print(f"unknown: {why}")
        return 0
    try:
        p = subprocess.run([str(exe), "models"], capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=60, stdin=subprocess.DEVNULL)
    except (OSError, subprocess.TimeoutExpired) as e:
        print(f"unknown: agy models failed: {e}")
        return 0
    if p.returncode != 0:
        print(f"unknown: agy models exited {p.returncode}: {(p.stderr or p.stdout).strip()[:200]}")
        return 0
    listed = listed_models(p.stdout)
    if not listed:
        print("unknown: agy models listed nothing")
        return 0
    stale = sorted({m for m in models()["agy"].values() if m not in listed})
    if stale:
        print("stale: not in `agy models`: " + " ".join(stale)
              + " (update scripts/review_models.json)")
        return 1
    print("ok: every agy model in review_models.json is listed")
    return 0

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
    "scripts/review_*.py", "scripts/review_models.json", "scripts/agent_check.py",
    "scripts/agent_guard.py",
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
        if call.get("subagent_type") not in REVIEWERS:
            return 0
        strong = models()["claude"]["critical"]
        if call.get("model") == strong:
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
          f"\"{strong}\" (skill dmq-review, \"Models\"). If the person named another model, keep it "
          f"and write \"{CHOSEN}\" in the prompt.", file=sys.stderr)
    return 2


def main(argv):
    if "--hook" in argv:
        return hook()
    try:
        if "--check-agy" in argv:
            return check_agy()
        if argv and argv[0] == "--role":
            if len(argv) != 2:
                raise ValueError("usage: review_model.py --role <" + "|".join(ROLES) + ">")
            print(role_line(argv[1]))
            return 0
        files = critical(changed(argv[0] if argv else None))
        if files:
            print(role_line("critical"))
            print("files: " + " ".join(files))
        else:
            print(role_line("usual"))
    except subprocess.CalledProcessError as e:
        print(f"review_model: {' '.join(e.cmd)} failed: {e.stderr.strip()}", file=sys.stderr)
        return 1
    except (OSError, ValueError) as e:  # ValueError includes a JSON error in the table
        print(f"review_model: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
