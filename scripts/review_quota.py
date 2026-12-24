#!/usr/bin/env python3
"""Has agy enough quota left for a cross-check review? Run before agy-review starts.

  python scripts/review_quota.py <model> [--critical]

Reads `agy usage --json` and prints one line:

  ok Gemini Models: weekly 98%, 5h 94%
  low Gemini Models: 5h 4% (resets 2026-12-13T18:16:38Z)
  unknown: <reason>

`<model>` is the `--model` the review will use; its name picks the quota group (gemini-* ->
"Gemini Models"). `low` means a window is under the threshold: 10% of the 5-hour or the weekly
limit, 20% with --critical (a review on the critical model uses far more). On `low` the
caller falls back to the calling agent's own reviewer and says so (skill dmq-review, "When the
other agent is out of quota"). `unknown` (agy missing, an error, output it can't read) means try
the review anyway: a quota failure during the run is caught there. Once the arguments are valid
the exit code is 0, whatever happens; the answer is the first word.

Runs only `agy usage --json`, which reads the account's quota and changes nothing. An `agy` found
inside the repository or the current directory is never run (Windows searches the current
directory first, so a planted `agy.cmd` would otherwise run under a command the guard allows).
"""
from __future__ import annotations

import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

THRESHOLD = 0.10
THRESHOLD_CRITICAL = 0.20


def group_for(model: str) -> str:
    """The prefix of the agy quota group a model is billed to."""
    m = model.lower()
    if m.startswith("gemini"):
        return "Gemini"
    if m.startswith(("claude", "gpt")):
        return "Claude and GPT"
    return ""


def assess(usage: dict, model: str, critical: bool = False) -> str:
    """The result line for a parsed `agy usage --json` object."""
    prefix = group_for(model)
    if not prefix:
        return f"unknown: no quota group for model {model}"
    try:
        groups = usage["command"]["data"]["groups"]
    except (KeyError, TypeError):
        return "unknown: agy usage output has no command.data.groups"
    group = next((g for g in groups if str(g.get("name", "")).startswith(prefix)), None)
    if group is None:
        return f"unknown: no quota group starting with {prefix!r}"
    limit = THRESHOLD_CRITICAL if critical else THRESHOLD
    name = group["name"]
    windows, low = [], []
    for b in group.get("buckets", []):
        window = b.get("window") or "?"
        frac = b.get("remaining_fraction")
        if not isinstance(frac, (int, float)):
            continue
        pct = int(frac * 100)
        windows.append(f"{window} {pct}%")
        if frac < limit:
            reset = b.get("reset_time")
            low.append(f"{window} {pct}%" + (f" (resets {reset})" if reset else ""))
    if not windows:
        return f"unknown: no quota windows in group {name}"
    if low:
        return f"low {name}: " + ", ".join(low)
    return f"ok {name}: " + ", ".join(windows)


def find_agy() -> tuple[Path | None, str]:
    """agy's path, or None and the reason. Never one inside the repository or the current
    directory: Windows searches the current directory first, so a planted agy.cmd would run.
    review_model.py --check-agy uses it too."""
    agy = shutil.which("agy")
    if not agy:
        return None, "agy not found on PATH"
    exe = Path(agy).resolve()
    if exe.parent == Path.cwd().resolve() or exe.is_relative_to(ROOT):
        return None, f"refusing to run {exe}: inside the repository or the current directory"
    return exe, ""


def read_usage() -> dict | str:
    """The parsed `agy usage --json` object, or the reason it couldn't be read."""
    exe, why = find_agy()
    if exe is None:
        return why
    try:
        p = subprocess.run([str(exe), "usage", "--json"], capture_output=True, text=True,
                           encoding="utf-8", errors="replace", timeout=60,
                           stdin=subprocess.DEVNULL)
    except (OSError, subprocess.TimeoutExpired) as e:
        return f"agy usage failed: {e}"
    if p.returncode != 0:
        return f"agy usage exited {p.returncode}: {(p.stderr or p.stdout).strip()[:200]}"
    try:
        return json.loads(p.stdout)
    except json.JSONDecodeError:
        return "agy usage printed no JSON"


def main(argv: list[str]) -> int:
    args = [a for a in argv if a != "--critical"]
    if len(args) != 1 or args[0].startswith("-"):
        print("usage: python scripts/review_quota.py <model> [--critical]", file=sys.stderr)
        return 2
    try:
        usage = read_usage()
        if isinstance(usage, str):
            line = f"unknown: {usage}"
        else:
            line = assess(usage, args[0], "--critical" in argv)
    except Exception as e:  # output of a shape assess() didn't expect: never a traceback
        line = f"unknown: {type(e).__name__}: {e}"
    print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
