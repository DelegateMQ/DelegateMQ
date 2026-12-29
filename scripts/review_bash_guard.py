#!/usr/bin/env python3
"""PreToolUse hook for the review agents: only read-only commands may run.

A subagent inherits the parent session's permission mode, so in a session that bypasses
permissions its Bash would be unrestricted. A hook runs in every mode. Exit code 2 blocks the
call and shows stderr to the agent; any other failure must also block, so the agent files run
this as `python ... || exit 2`.

  review_bash_guard.py          dmq-reviewer: read-only git, check_rules.py on the tree or on
                                library files, review_snapshot.py, review_model.py <range>
  review_bash_guard.py --agy    agy-reviewer: the above plus the one agy review command and
                                review_quota.py <model> (runs `agy usage --json`)

Commands are checked against an allow-list of characters rather than a list of dangerous ones:
shells have too many ways to run a nested command (`$(...)`, backticks, `<(...)` in bash,
`(...)` and `@(...)` in PowerShell). See skill dmq-review.

No argument may point outside the repository: `git diff <path> <path>` switches to --no-index
by itself when a path is outside the working tree, and would read any file.
"""
from __future__ import annotations

import json
import re
import shlex
import sys

# No $ ` ( ) < > | ; & { } \ @ ^ % * or newline: nothing that can nest, chain or redirect a
# command, in bash, PowerShell or cmd.exe (^ and % are cmd.exe's escape and variables), and no
# glob: before bash 5.2, `.*` matches `..`, which would get around the outside-path check.
SAFE_CHARS = re.compile(r"[A-Za-z0-9 ._/:=~+,\"'-]*")
# --output writes a file; --ext (and abbreviations of --ext-diff) runs an external program.
BAD_OPTIONS = re.compile(r"--output|--ext|--no-index")
# An absolute, home or drive path (C:x too, relative to that drive's folder), at the start of
# an argument or after = or :.
OUTSIDE_START = re.compile(r"(?:^|[=:])(?:[/~]|[A-Za-z]:)")

PY = r"(python3?|py)"
READ_GIT = re.compile(
    r"git (status|diff|log|show|rev-parse|ls-files)( .*)?"
    r"|git branch (--show-current|--list|-a|-r|-v|-vv)"
)
# Reads the library and prints findings. Files only: --write-baseline writes a file.
CHECK_RULES = re.compile(PY + r" scripts/check_rules\.py( --list| src/delegate-mq/[\w./-]+( src/delegate-mq/[\w./-]+)*)?")
# Writes only a git object, never a file, the index or a ref.
SNAPSHOT = re.compile(PY + r" scripts/review_snapshot\.py( --range)?")
# Picks the review model: reads git and review_models.json, writes nothing. A range or
# --role <role> only (never --hook, never --check-agy, which runs agy).
REVIEW_MODEL = re.compile(PY + r" scripts/review_model\.py( [\w~][\w./~-]*\.\.\.?[\w~][\w./~-]*"
                          r"| --role (usual|critical|runner))?")
# Reads agy's quota (`agy usage --json`), writes nothing. A model name and --critical only.
QUOTA = re.compile(PY + r" scripts/review_quota\.py [\w.-]+( --critical)?")
# The command in .claude/skills/agy-review/SKILL.md, on one line. The prompt may hold anything
# but what would end or expand a double-quoted string.
AGY = re.compile(
    r'agy( -r "[\w-]+")? --model [\w.-]+ --sandbox'
    r' --settings (\.claude/skills/agy-review/review-settings\.json'
    r'|"\.claude/skills/agy-review/review-settings\.json")'
    r' --output-format json --print-timeout \w+'
    r' -p "[^"$`\\\n]*"'
)

MESSAGE = (
    "Blocked: review agents are read-only. Allowed, on one line, with no pipes, redirection or "
    "$(...): git status/diff/log/show/rev-parse/ls-files, git branch --show-current/--list, "
    "python scripts/check_rules.py [src/delegate-mq/<file>...], "
    "python scripts/review_snapshot.py [--range], python scripts/review_model.py <base>...<id> or --role <role>{agy}. "
    "Use Read, Grep and Glob for everything else."
)


def outside(arg: str) -> bool:
    """Could this argument name a path outside the repository?"""
    if OUTSIDE_START.search(arg) or "../" in arg:
        return True
    return any(p == ".." or p.endswith("/..") for p in re.split(r"[=:]", arg))


def allowed(command: str, agy: bool = False) -> bool:
    command = command.strip()
    if agy and AGY.fullmatch(command):
        return True
    if not SAFE_CHARS.fullmatch(command) or BAD_OPTIONS.search(command):
        return False
    # Quotes can hide an option from the check above (--"output"=x): check each argument as
    # the shell will pass it.
    try:
        args = shlex.split(command)
    except ValueError:  # unbalanced quotes
        return False
    if any(BAD_OPTIONS.search(a) for a in args):
        return False
    if any(outside(a) for a in args[1:]):
        return False
    if agy and QUOTA.fullmatch(command):
        return True
    return any(p.fullmatch(command) for p in (READ_GIT, CHECK_RULES, SNAPSHOT, REVIEW_MODEL))


def main(argv: list[str]) -> int:
    agy = "--agy" in argv
    try:
        command = json.load(sys.stdin)["tool_input"]["command"]
        ok = isinstance(command, str) and allowed(command, agy)
    except Exception:  # anything unexpected blocks
        ok = False
    if ok:
        return 0
    extra = (", python scripts/review_quota.py <model> [--critical], and the agy command in "
             ".claude/skills/agy-review/SKILL.md") if agy else ""
    print(MESSAGE.format(agy=extra), file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
