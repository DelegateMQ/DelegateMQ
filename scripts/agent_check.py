#!/usr/bin/env python3
"""PostToolUse hook: check a file right after an AI agent edits it, so the agent fixes a problem
at once instead of finding it at commit or in CI.

  agent_check.py          Claude Code (.claude/settings.json): exit 2 with the problems on stderr
  agent_check.py --agy    Antigravity (.agents/hooks.json): prints {"overwriteResult": ...}, or {}

What it checks, by the file edited:
  src/delegate-mq/**/*.{h,hpp,c,cpp}   scripts/check_rules.py on that file (new findings only;
                                       the baseline still applies)
  .claude/skills/**                    syncs .agents/skills (Antigravity's copy)

Only files in this repository. It never blocks an edit (the edit has already happened): it
reports. Any failure of its own is silent, so a broken check never gets in the agent's way.
"""
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIB = "src/delegate-mq/"
SOURCES = (".h", ".hpp", ".c", ".cpp")
# Below the hook's own 60 s limit, so a slow check ends here, quietly, and not by being killed.
TIMEOUT = 40
LOCK_WAIT = 10  # seconds; LOCK_WAIT + TIMEOUT stays under the 60 s hook limit
# Parallel edits to skill files run this hook at once; the sync deletes and copies whole
# folders, so it runs under a lock: a folder in the temp directory, one per clone.
LOCK = os.path.join(tempfile.gettempdir(),
                    "dmq-skill-sync-" + hashlib.sha1(ROOT.encode()).hexdigest()[:12] + ".lock")
STALE = 60  # seconds: a lock older than this was left by a killed hook
# agy's file tools name the path differently; Claude Code's use file_path.
PATH_KEYS = ("file_path", "Path", "TargetFile", "AbsolutePath")


def edited_path(event):
    args = event.get("tool_input") or (event.get("toolCall") or {}).get("args") or {}
    for key in PATH_KEYS:
        value = args.get(key)
        if isinstance(value, str) and value:
            if value.startswith('"'):           # agy sometimes passes arguments JSON-encoded
                try:
                    value = json.loads(value)
                except ValueError:
                    pass
            return value
    return None


def relative(path):
    """The path relative to the repository with forward slashes, or None if outside it."""
    full = os.path.abspath(path if os.path.isabs(path) else os.path.join(ROOT, path))
    try:
        rel = os.path.relpath(full, ROOT)
    except ValueError:                          # another drive on Windows
        return None
    rel = rel.replace(os.sep, "/")
    return None if rel.startswith("../") or rel == ".." else rel


def run(*args):
    p = subprocess.run([sys.executable, *args], cwd=ROOT, capture_output=True, text=True,
                       timeout=TIMEOUT, stdin=subprocess.DEVNULL, encoding="utf-8", errors="replace")
    return p.returncode, (p.stdout + p.stderr).strip()


class sync_lock:
    """Serializes the skill sync across hooks running at once. Gives up waiting after
    LOCK_WAIT and syncs anyway: a later edit or the --check in CI catches a bad copy."""

    def __enter__(self):
        deadline = time.monotonic() + LOCK_WAIT
        while True:
            try:
                os.mkdir(LOCK)
                self.held = True
                return self
            except FileExistsError:
                try:
                    if time.time() - os.path.getmtime(LOCK) > STALE:
                        # Rename first: of two hooks that both see it stale, only one rename
                        # succeeds, so only one goes on to take the lock.
                        stale = f"{LOCK}.{os.getpid()}"
                        os.rename(LOCK, stale)
                        os.rmdir(stale)
                        continue
                except OSError:
                    pass
            if time.monotonic() > deadline:
                self.held = False
                return self
            time.sleep(0.1)

    def __exit__(self, *exc):
        if self.held:
            try:
                os.rmdir(LOCK)
            except OSError:
                pass


def problems(rel):
    """Text describing what is wrong with the file, or '' when nothing is."""
    if not os.path.isfile(os.path.join(ROOT, rel)):
        return ""
    if rel.startswith(LIB) and rel.endswith(SOURCES):
        code, out = run(os.path.join("scripts", "check_rules.py"), rel)
        if code == 1:
            lines = [ln for ln in out.splitlines() if "(NEW)" in ln]
            return (f"{rel} breaks a library rule (CLAUDE.md, skill dmq-library; an exception "
                    "needs a `// dmq-allow: <rule> (reason)` comment):\n" + "\n".join(lines or [out]))
        return ""
    if rel.startswith(".claude/skills/"):
        # Antigravity's copy follows at once; stage .agents/skills along with the skill.
        with sync_lock():
            code, out = run(os.path.join("scripts", "sync_agent_skills.py"))
        return f"Skill edited, but syncing .agents/skills failed:\n{out}" if code else ""
    return ""


def main(argv):
    agy = "--agy" in argv
    try:
        event = json.load(sys.stdin)
        # agy runs this hook after a failed edit too, with "error" set: its result must stay.
        path = None if event.get("error") else edited_path(event)
        rel = relative(path) if path else None
        text = problems(rel) if rel else ""
    except Exception:  # a broken check must never get in the agent's way
        text = ""
    if agy:
        # agy can only replace the tool's result; an edit's result is a short confirmation.
        print(json.dumps({"overwriteResult": f"The edit was applied. Check after the edit: {text}"}
                         if text else {}))
        return 0
    if text:
        print(text, file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
