#!/usr/bin/env python3
"""Mirror Claude Code skills to the folders Google Antigravity (agy) reads.

.claude/skills/ is the master copy. Edit skills there, then run this script.

  python scripts/sync_agent_skills.py           # .claude/skills -> .agents/skills
  python scripts/sync_agent_skills.py --user    # also ~/.claude/skills -> ~/.gemini/antigravity-cli/skills
  python scripts/sync_agent_skills.py --check   # exit 1 if .agents/skills is out of date

Only skill folders that exist in the source are written or checked; other
skills already in a destination are left alone.
"""
import argparse
import filecmp
import shutil
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
HOME = Path.home()

PROJECT = (REPO / ".claude" / "skills", REPO / ".agents" / "skills")
USER = (HOME / ".claude" / "skills", HOME / ".gemini" / "antigravity-cli" / "skills")


def skills(src: Path):
    """Skill folders in src: subfolders holding a SKILL.md."""
    if not src.is_dir():
        return []
    return sorted(p for p in src.iterdir() if (p / "SKILL.md").is_file())


def same_tree(a: Path, b: Path) -> bool:
    if not b.is_dir():
        return False
    cmp = filecmp.dircmp(a, b)
    if cmp.left_only or cmp.right_only or cmp.funny_files:
        return False
    _, mismatch, errors = filecmp.cmpfiles(a, b, cmp.common_files, shallow=False)
    if mismatch or errors:
        return False
    return all(same_tree(a / d, b / d) for d in cmp.common_dirs)


def sync(src: Path, dst: Path, check: bool) -> int:
    stale = 0
    for skill in skills(src):
        target = dst / skill.name
        if same_tree(skill, target):
            continue
        stale += 1
        if check:
            print(f"out of date: {target}")
            continue
        if target.exists():
            shutil.rmtree(target)
        shutil.copytree(skill, target)
        print(f"synced: {skill} -> {target}")
    return stale


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--user", action="store_true", help="also mirror the user-level skills")
    ap.add_argument("--check", action="store_true", help="report differences, change nothing")
    args = ap.parse_args()

    pairs = [PROJECT] + ([USER] if args.user else [])
    stale = sum(sync(src, dst, args.check) for src, dst in pairs)
    if args.check and stale:
        print("run: python scripts/sync_agent_skills.py")
        return 1
    if not stale:
        print("skills already in sync")
    return 0


if __name__ == "__main__":
    sys.exit(main())
