#!/usr/bin/env python3
"""Make a commit that freezes the working tree for a code review, and print its id.

The commit holds everything a review should see: committed, staged, unstaged and untracked
files (not gitignored ones). Its parent is HEAD. It is built in a temporary copy of the index:
the real index, the working tree and the branches are not touched, and no ref points to it
(git removes it some weeks later). A reviewer then reads `git show <id>:<path>`, so edits made
while the review runs do not change what it sees.

  python scripts/review_snapshot.py           # prints <id>
  python scripts/review_snapshot.py --range   # prints <base>...<id>, the default review scope

The default scope is what has not been pushed yet: the base is the current branch's upstream
(origin/feature/<issue>-<name> on an issue branch), or master when the branch has none. Both ends
are commit ids, so the range can go into an agy prompt, whose settings deny `@{...}`.
See skill dmq-review.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def git(*args: str, env: dict | None = None) -> str:
    return subprocess.run(["git", *args], cwd=ROOT, check=True, capture_output=True, text=True,
                          env=env, encoding="utf-8", errors="replace").stdout.strip()


def snapshot() -> str:
    index = Path(git("rev-parse", "--git-path", "index"))
    if not index.is_absolute():
        index = ROOT / index
    head = git("rev-parse", "HEAD")
    with tempfile.TemporaryDirectory() as tmp:
        tmp_index = Path(tmp) / "index"
        if index.exists():
            shutil.copyfile(index, tmp_index)
        env = {**os.environ, "GIT_INDEX_FILE": str(tmp_index)}
        git("add", "--all", env=env)
        tree = git("write-tree", env=env)
    # A fixed identity: the commit is thrown away, and git may have none configured.
    ident = {**os.environ, "GIT_AUTHOR_NAME": "review snapshot", "GIT_AUTHOR_EMAIL": "review@localhost",
             "GIT_COMMITTER_NAME": "review snapshot", "GIT_COMMITTER_EMAIL": "review@localhost"}
    return git("commit-tree", tree, "-p", head, "-m", "review snapshot", env=ident)


def resolve(ref: str) -> str | None:
    try:
        return git("rev-parse", "--verify", "--quiet", ref + "^{commit}")
    except subprocess.CalledProcessError:
        return None


def default_base() -> str:
    """The commit the default review scope starts from: the upstream, else master.

    On a master with no upstream, local master is HEAD itself: origin/master comes first then,
    so unpushed commits stay in the scope."""
    upstream = resolve("@{upstream}")
    if upstream:
        return upstream
    head = resolve("HEAD")
    master, origin = resolve("master"), resolve("origin/master")
    if master and master == head and origin:
        return origin
    base = master or origin
    if not base:
        raise RuntimeError("no upstream branch and no master to review against")
    return base


if __name__ == "__main__":
    try:
        sid = snapshot()
        print(f"{default_base()}...{sid}" if "--range" in sys.argv[1:] else sid)
    except subprocess.CalledProcessError as e:
        print(f"review_snapshot: {' '.join(e.cmd)} failed: {e.stderr.strip()}", file=sys.stderr)
        sys.exit(1)
    except RuntimeError as e:
        print(f"review_snapshot: {e}", file=sys.stderr)
        sys.exit(1)
