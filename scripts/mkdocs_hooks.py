"""MkDocs hooks for DelegateMQ.

Keeps all existing Markdown files in their repo locations as the single source
of truth:
  1. Stages root README.md, CHANGELOG.md, tools/TOOLS.md (+ screenshots), and
     flagship example docs into the MkDocs virtual file tree without copying
     or duplicating them in docs/.
  2. Rewrites relative links so intra-doc links resolve inside the built site
     and links to C++ source files / unstaged samples point to GitHub.
  3. Writes llms.txt and llms-full.txt (scripts/llms_full.py) to the site
     root for coding agents, built from the current sources on every deploy.
"""

from __future__ import annotations

import os
import posixpath
import re
import sys
from pathlib import Path
from urllib.parse import urlsplit

from mkdocs.structure.files import File

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))
import llms_full  # noqa: E402  (scripts/ isn't on the path when MkDocs loads this hook)
GITHUB_BASE = "https://github.com/DelegateMQ/DelegateMQ"

# (repo-relative source path, mkdocs virtual dest path under docs_dir)
STAGED_FILES: list[tuple[str, str]] = [
    ("README.md", "index.md"),
    ("CHANGELOG.md", "CHANGELOG.md"),
    ("tools/TOOLS.md", "tools/TOOLS.md"),
    ("tools/dmq-monitor-screenshot.png", "tools/dmq-monitor-screenshot.png"),
    ("tools/dmq-spy-screenshot.png", "tools/dmq-spy-screenshot.png"),
    ("tools/dmq-thread-screenshot.png", "tools/dmq-thread-screenshot.png"),
    ("tools/plot-juggler.png", "tools/plot-juggler.png"),
    ("example/pumptron/PUMPTRON.md", "examples/pumptron.md"),
    ("example/pumptron/pumptron_architecture.svg", "examples/pumptron/pumptron_architecture.svg"),
    ("example/pumptron/pumptron_gui.png", "examples/pumptron/pumptron_gui.png"),
    ("example/pumptron/pumptron_plotjuggler.png", "examples/pumptron/pumptron_plotjuggler.png"),
    ("example/cellutron/CELLUTRON.md", "examples/cellutron.md"),
    ("example/cellutron/cellutron.png", "examples/cellutron/cellutron.png"),
    ("example/cellutron/cellutron_architecture.svg", "examples/cellutron/cellutron_architecture.svg"),
    ("example/cellutron/cell_process_sm.svg", "examples/cellutron/cell_process_sm.svg"),
    ("example/cellutron/pneumatics.svg", "examples/cellutron/pneumatics.svg"),
    ("example/cellutron/pump_process_sm.svg", "examples/cellutron/pump_process_sm.svg"),
    ("example/platformio/PLATFORMIO.md", "examples/platformio.md"),
    ("example/sample-code/README.md", "examples/sample-code.md"),
    ("example/sample-projects/README.md", "examples/sample-projects.md"),
]

# Built dynamically in on_files so native docs/* and staged files share one map
_DEST_TO_REPO: dict[str, str] = {}
_REPO_TO_DEST: dict[str, str] = {}

_FENCE_RE = re.compile(r"^[ \t]*(`{3,}|~{3,})")
_MD_LINK_RE = re.compile(r"(!?\[[^\]]*\])\(([^)\s]+)(\s+\"[^\"]*\")?\)")
_HTML_ATTR_RE = re.compile(r"""(<(?:a|img)\b[^>]*?\b(?:href|src)\s*=\s*)(["'])([^"']+)\2""", re.IGNORECASE)


def on_files(files, config):
    _DEST_TO_REPO.clear()
    _REPO_TO_DEST.clear()

    # Record native files already under docs/
    for f in files:
        dest = f.src_uri.replace("\\", "/")
        repo_path = f"docs/{dest}"
        _DEST_TO_REPO[dest] = repo_path
        _REPO_TO_DEST[repo_path] = dest

    # Stage repo-level docs and images into MkDocs without duplicating them on disk
    for repo_rel, dest_rel in STAGED_FILES:
        src_path = REPO_ROOT / repo_rel
        if not src_path.is_file():
            continue
        _DEST_TO_REPO[dest_rel] = repo_rel
        _REPO_TO_DEST[repo_rel] = dest_rel
        if dest_rel.endswith(".md"):
            content = src_path.read_text(encoding="utf-8")
            generated = File.generated(config, dest_rel, content=content)
        else:
            generated = File.generated(config, dest_rel, content=src_path.read_bytes())
        files.append(generated)

    return files


def _rewrite_url(
    raw_url: str,
    page_repo_dir: str,
    page_dest_dir: str,
    *,
    is_html: bool = False,
    use_directory_urls: bool = True,
) -> str:
    if not raw_url or raw_url.startswith(("#", "mailto:", "data:")):
        return raw_url
    parsed = urlsplit(raw_url)
    if parsed.scheme or parsed.netloc:
        return raw_url

    path_part = parsed.path
    if not path_part:
        return raw_url

    fragment = f"#{parsed.fragment}" if parsed.fragment else ""
    query = f"?{parsed.query}" if parsed.query else ""

    # Resolve relative to the page's actual location in the repository
    resolved = posixpath.normpath(posixpath.join(page_repo_dir, path_part))
    if resolved.startswith("./"):
        resolved = resolved[2:]

    # 1. Target is another page or asset in the MkDocs site
    if resolved in _REPO_TO_DEST:
        target_dest = _REPO_TO_DEST[resolved]
        if is_html and target_dest.endswith(".md"):
            if use_directory_urls:
                if target_dest == "index.md":
                    target_dest = "."
                elif target_dest.endswith("/index.md"):
                    target_dest = target_dest[: -len("/index.md")]
                else:
                    target_dest = target_dest[:-3] + "/"
            else:
                target_dest = target_dest[:-3] + ".html"
        rel = posixpath.relpath(target_dest, page_dest_dir)
        if is_html and target_dest.endswith("/") and not rel.endswith("/"):
            rel += "/"
        return f"{rel}{query}{fragment}"

    # 2. Target is a real file or directory in the repo -> link to GitHub
    fs_path = REPO_ROOT / resolved
    if fs_path.exists():
        kind = "tree" if fs_path.is_dir() else "blob"
        return f"{GITHUB_BASE}/{kind}/master/{resolved}{query}{fragment}"

    # 3. Leave unresolved paths untouched so `mkdocs build --strict` flags broken links
    return raw_url


def on_page_markdown(markdown: str, page, config, files) -> str:
    dest_uri = page.file.src_uri.replace("\\", "/")
    repo_rel = _DEST_TO_REPO.get(dest_uri, f"docs/{dest_uri}")
    page_repo_dir = posixpath.dirname(repo_rel) or "."
    page_dest_dir = posixpath.dirname(dest_uri) or "."

    # Raw HTML tags (<img src>, <a href>) are not rewritten by MkDocs for directory URLs,
    # so compute their relative base from the page's actual rendered HTML directory.
    use_dir_urls = bool(config.get("use_directory_urls", True))
    if use_dir_urls and dest_uri.endswith(".md"):
        if dest_uri == "index.md":
            page_html_dir = "."
        elif dest_uri.endswith("/index.md"):
            page_html_dir = dest_uri[: -len("/index.md")]
        else:
            page_html_dir = dest_uri[:-3]
    else:
        page_html_dir = page_dest_dir

    def replace_md(m: re.Match) -> str:
        prefix, url, title = m.group(1), m.group(2), m.group(3) or ""
        new_url = _rewrite_url(url, page_repo_dir, page_dest_dir)
        return f"{prefix}({new_url}{title})"

    def replace_html(m: re.Match) -> str:
        prefix, quote, url = m.group(1), m.group(2), m.group(3)
        new_url = _rewrite_url(
            url,
            page_repo_dir,
            page_html_dir,
            is_html=True,
            use_directory_urls=use_dir_urls,
        )
        return f"{prefix}{quote}{new_url}{quote}"

    out_lines: list[str] = []
    in_fence: str | None = None
    for line in markdown.splitlines(keepends=True):
        fence_match = _FENCE_RE.match(line)
        if fence_match:
            marker = fence_match.group(1)
            if in_fence is None:
                in_fence = marker[0]
            elif marker[0] == in_fence and len(marker) >= 3:
                in_fence = None
            out_lines.append(line)
            continue

        if in_fence is None:
            line = _MD_LINK_RE.sub(replace_md, line)
            line = _HTML_ATTR_RE.sub(replace_html, line)
        out_lines.append(line)

    return "".join(out_lines)


def on_page_context(context, page, config, nav):
    # Ensure the "Edit this page" link points to the real repo path for staged files
    dest_uri = page.file.src_uri.replace("\\", "/")
    repo_rel = _DEST_TO_REPO.get(dest_uri)
    if repo_rel and page.edit_url:
        page.edit_url = f"{GITHUB_BASE}/edit/master/{repo_rel}"
    return context


def on_post_build(config):
    # llms.txt convention (https://llmstxt.org): the summary and the full docs
    # at the site root, for coding agents. Generated, never committed.
    site_dir = Path(config["site_dir"])
    (site_dir / "llms.txt").write_text(
        (REPO_ROOT / "llms.txt").read_text(encoding="utf-8"), encoding="utf-8", newline="\n")
    (site_dir / "llms-full.txt").write_text(llms_full.build(), encoding="utf-8", newline="\n")
