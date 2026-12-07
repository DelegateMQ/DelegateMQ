"""
Module: llms_full.py
Description:
    Builds llms-full.txt: llms.txt followed by the documentation a coding
    agent needs to write DelegateMQ code, in one plain-text file (the
    llms.txt convention's "full" companion, https://llmstxt.org).

    The docs build (scripts/mkdocs_hooks.py) writes it, with llms.txt, to the
    site root, so it is always generated from the current sources and never
    committed. Run this script to produce a local copy.

    The document list is DOCS below: API and usage docs, not the changelog,
    comparisons or the safety self-assessment. A new user-facing doc that an
    agent should read goes there too.

Usage:
    python scripts/llms_full.py                 # writes llms-full.txt in the current directory
    python scripts/llms_full.py -o out/llms-full.txt
"""

from __future__ import annotations

import argparse
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
GITHUB_BLOB = "https://github.com/DelegateMQ/DelegateMQ/blob/master/"

# Repo-relative paths, in reading order: rules and map first, then by topic.
DOCS: list[str] = [
    "docs/APP-GUIDE.md",
    "docs/REFERENCE.md",
    "docs/TUTORIAL.md",
    "docs/CHOOSING.md",
    "docs/BUILD.md",
    "example/platformio/PLATFORMIO.md",
    "docs/SIGNALS.md",
    "docs/DATABUS.md",
    "docs/DETAILS.md",
    "docs/INTEROP.md",
    "docs/PORTING.md",
    "tools/TOOLS.md",
    "example/sample-code/README.md",
    "example/sample-projects/README.md",
]


def build() -> str:
    """Return the llms-full.txt text. Raises FileNotFoundError if a listed doc is missing."""
    parts = [(REPO_ROOT / "llms.txt").read_text(encoding="utf-8").rstrip() + "\n"]
    for rel in DOCS:
        text = (REPO_ROOT / rel).read_text(encoding="utf-8").rstrip()
        # Relative links inside each doc are relative to its own folder in the repo
        parts.append(
            "\n\n"
            + "=" * 80 + "\n"
            + f"Source: {rel} ({GITHUB_BLOB}{rel})\n"
            + "Relative links in this section are relative to that file's folder in the repository.\n"
            + "=" * 80 + "\n\n"
            + text + "\n"
        )
    return "".join(parts)


def main() -> int:
    parser = argparse.ArgumentParser(description="Build llms-full.txt from llms.txt and the docs.")
    parser.add_argument("-o", "--output", default="llms-full.txt", help="output file (default: llms-full.txt)")
    args = parser.parse_args()
    text = build()
    out = Path(args.output)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(text, encoding="utf-8", newline="\n")
    print(f"llms_full: wrote {out} ({len(text) // 1024} KB, {len(DOCS) + 1} documents)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
