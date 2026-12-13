"""
Module: check_rules.py
Description:
    Source checks for the library rules in CLAUDE.md (details: skill dmq-library) that a compiler doesn't
    enforce: no iostreams or heap containers in code that can run on an MCU,
    no atomic read-modify-write, BAD_ALLOC() instead of throw, logging through
    DMQ_LOG_*, FreeRTOS headers through FreeRTOSHeaders.h, library includes
    with the delegate-mq/ prefix, and the self-guarding layout of library .cpp
    files.

    Scans src/delegate-mq (library code only: example/, test/, tools/ and
    interop/ are application code). Comments and string literals are ignored.
    A line can opt out of one rule with a comment naming it and the reason:

        std::vector<int> v;   // dmq-allow: heap-container (desktop-only helper)

    The comment may also sit alone on the line above. Each opt-out is a
    documented exception, so reviewers see it.

    Exit code 0 if clean, 1 if any rule is broken. Under GitHub Actions each
    finding is also printed as an ::error annotation on the line.

Usage:
    python scripts/check_rules.py                    # check the tree
    python scripts/check_rules.py --list             # list the rules
    python scripts/check_rules.py --write-baseline   # record today's findings
    python scripts/check_rules.py <file>...          # check only these library files

    With files (absolute, or relative to the current directory or the
    repository root), only those are checked, against the same baseline.
    A path that is not a library source file exits 2, so a typo never
    passes as clean. The after-edit hook (scripts/agent_check.py) uses this.

Baseline:
    scripts/check_rules_baseline.txt lists findings that predate the check,
    as "<file> <rule> <count>". They are reported but don't fail the run;
    a file gaining more findings of a rule than its baseline count does.
    Fix one, then lower (or drop) its line: the run says when a count can
    shrink. Never raise a count to get a new violation through.
"""

import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASELINE = os.path.join(ROOT, "scripts", "check_rules_baseline.txt")
LIB = os.path.join(ROOT, "src", "delegate-mq")
UNITY = os.path.join(ROOT, "src", "DelegateMQ.cpp")

# Desktop-only code (skill dmq-library, "Port Exception"): never compiled for an MCU,
# so it may use std:: primitives directly. Paths relative to src/delegate-mq.
DESKTOP_TRANSPORTS = (
    "port/transport/zeromq/", "port/transport/nng/", "port/transport/mqtt/",
    "port/transport/serial/", "port/transport/linux-", "port/transport/win32-",
    "port/transport/can/SocketCanBus.h",
)
DESKTOP_OS = ("port/os/stdlib/", "port/os/win32/", "port/os/posix/", "port/os/qt/")


def is_desktop_transport(rel):
    return rel.startswith(DESKTOP_TRANSPORTS)


def is_desktop(rel):
    return is_desktop_transport(rel) or rel.startswith(DESKTOP_OS)


def mcu_code(rel):
    """Where CLAUDE.md bans iostreams: everything that can run on an MCU, plus
    the desktop OS ports (kept alike). Not the serializer adapters, which
    serialize the application's own types."""
    if rel.startswith(("delegate/", "extras/", "port/os/", "port/fault/")):
        return True
    return rel.startswith("port/transport/") and not is_desktop_transport(rel)


class Rule:
    def __init__(self, name, pattern, message, applies, raw=False):
        self.name = name
        self.regex = re.compile(pattern)
        self.message = message
        self.applies = applies      # rel path -> bool
        self.raw = raw              # match against the line with strings kept (#include <...>)


RULES = [
    Rule("iostream",
         r"#\s*include\s*<(iostream|sstream|fstream|ostream|istream|iomanip)>"
         r"|\bstd::(cout|cerr|clog|cin|w?(o|i)?stringstream|ifstream|ofstream|fstream)\b",
         "no iostreams in code that can run on an MCU (~200 KB of flash): use printf/snprintf "
         "or DMQ_LOG_* (skill dmq-library, 'Byte Buffers, Not Streams')",
         mcu_code, raw=True),
    Rule("heap-container",
         r"\bstd::(vector|deque|list|map|multimap|unordered_map|unordered_set|unordered_multimap|set)\s*<",
         "no std heap containers in library code: use std::array, xlist, xmap, xmultimap "
         "(skill dmq-library, 'Memory Allocation')",
         lambda rel: not is_desktop(rel)
         and rel != "delegate/DelegateOpt.h"            # the std:: fallbacks of the x* aliases
         and not rel.startswith("extras/allocator/")    # the x* containers themselves
         and not rel.startswith("port/serialize/")),    # serialize the application's own std:: types
    Rule("atomic-rmw",
         r"\.(fetch_add|fetch_sub|fetch_and|fetch_or|fetch_xor|exchange|compare_exchange_weak|compare_exchange_strong)\s*\(",
         "no atomic read-modify-write in code that builds for every port (no LDREX/STREX on "
         "Cortex-M0): plain load()/store() with one writer, or dmq::detail::LockedAdd/"
         "LockedExchange/LockedMax (delegate/LockedAtomic.h) (skill dmq-rtos-port, 'Atomics in embedded code')",
         lambda rel: not is_desktop(rel) and rel != "delegate/LockedAtomic.h"),
    Rule("throw-bad-alloc",
         r"\bthrow\s+std::bad_alloc\b",
         "use BAD_ALLOC(), which faults instead of throwing under DMQ_ASSERTS "
         "(skill dmq-library, 'Exception vs. Assert')",
         lambda rel: not rel.startswith("extras/util/Fault") and rel != "delegate/DelegateOpt.h"),
    Rule("raw-log",
         r"\bESP_LOG[EWIDV]\s*\(|\bspdlog::(info|warn|error|debug|trace|critical|log)\b",
         "log through DMQ_LOG_ERR/WRN/INF/DBG so the application's SetLogHandler() sees it "
         "(skill dmq-library, 'Logging')",
         lambda rel: rel not in ("extras/util/Log.h", "extras/util/LogSinks.h")),  # the log handlers themselves
    Rule("freertos-include",
         r"#\s*include\s*[<\"](freertos/)?(FreeRTOS|task|queue|semphr|timers|event_groups)\.h[>\"]",
         "include FreeRTOS through port/os/freertos/FreeRTOSHeaders.h (ESP-IDF puts the headers "
         "under freertos/) (skill dmq-rtos-port, 'FreeRTOS port portability')",
         lambda rel: rel.startswith("port/os/freertos/") and rel != "port/os/freertos/FreeRTOSHeaders.h",
         raw=True),
    Rule("include-prefix",
         r"#\s*include\s*[<\"](\.\.?/|(delegate|extras|port)/|DelegateMQ\.h[>\"])",
         'include another library header as "delegate-mq/<path>" (include root src/), not '
         '"../", "./" or a path from src/delegate-mq; a bare name is only for a header in the '
         "same folder (skill dmq-library, 'Includes')",
         lambda rel: True, raw=True),
]


def strip_code(text):
    """Blank out comments and string/char literals, keeping line structure,
    so the rules see code only. Returns (code_lines, raw_lines); raw keeps
    strings but not comments (for #include <...> / "..." checks)."""
    code = []
    raw = []
    i, n = 0, len(text)
    state = None    # None, 'line', 'block', 'str', 'chr'
    buf_code, buf_raw = [], []
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state is None:
            if c == "/" and nxt == "/":
                state = "line"; i += 2; continue
            if c == "/" and nxt == "*":
                state = "block"; i += 2; buf_code.append("  "); buf_raw.append("  "); continue
            if c == '"':
                # Raw string literal R"delim( ... )delim"
                m = re.match(r'R"([^(\s]*)\(', text[i - 1:i + 20]) if i > 0 and text[i - 1] == "R" else None
                if m:
                    end = text.find(")" + m.group(1) + '"', i)
                    end = n if end < 0 else end + len(m.group(1)) + 2
                    seg = text[i:end]
                    buf_code.append(re.sub(r"[^\n]", " ", seg))
                    buf_raw.append(seg)
                    i = end
                    continue
                state = "str"; buf_code.append('"'); buf_raw.append('"'); i += 1; continue
            if c == "'":
                state = "chr"; buf_code.append("'"); buf_raw.append("'"); i += 1; continue
            buf_code.append(c); buf_raw.append(c); i += 1; continue
        if state == "line":
            if c == "\n":
                state = None; buf_code.append(c); buf_raw.append(c)
            i += 1; continue
        if state == "block":
            if c == "*" and nxt == "/":
                state = None; i += 2; continue
            ch = "\n" if c == "\n" else " "
            buf_code.append(ch); buf_raw.append(ch); i += 1; continue
        # inside a string or char literal
        if c == "\\" and i + 1 < n:
            buf_code.append("  " if nxt != "\n" else " \n"); buf_raw.append(c + nxt); i += 2; continue
        if (state == "str" and c == '"') or (state == "chr" and c == "'"):
            state = None; buf_code.append(c); buf_raw.append(c); i += 1; continue
        if c == "\n":       # unterminated literal: don't swallow the file
            state = None; buf_code.append(c); buf_raw.append(c); i += 1; continue
        buf_code.append(" "); buf_raw.append(c); i += 1
    return "".join(buf_code).split("\n"), "".join(buf_raw).split("\n")


ALLOW = re.compile(r"dmq-allow:\s*([\w-]+(?:\s*,\s*[\w-]+)*)")


def allowed(lines, idx, rule):
    """A 'dmq-allow: <rule>' comment on this line or alone on the line above."""
    for j in (idx, idx - 1):
        if 0 <= j < len(lines):
            line = lines[j]
            if j == idx - 1 and not line.strip().startswith("//"):
                continue
            m = ALLOW.search(line)
            if m and rule in [r.strip() for r in m.group(1).split(",")]:
                return True
    return False


def check_rules(rel, text, findings):
    orig = text.split("\n")
    code, raw = strip_code(text)
    for rule in RULES:
        if not rule.applies(rel):
            continue
        source = raw if rule.raw else code
        for idx, line in enumerate(source):
            if rule.regex.search(line) and not allowed(orig, idx, rule.name):
                findings.append((rel, idx + 1, rule.name, rule.message))


BARE_INCLUDE = re.compile(r'^\s*#\s*include\s*"([^"/\\]+)"')


def check_bare_includes(rel, text, lib_files, findings):
    """include-prefix, the part a regex can't see: a bare "Name.h" is only for
    a header in the same folder. Flag one that names a library header in
    another folder (it resolves only through an extra include path, or to an
    application's own header of that name). A name that isn't a library file
    (an RTOS or stack header) is left alone."""
    _, raw = strip_code(text)
    orig = text.split("\n")
    folder = os.path.dirname(rel)
    for idx, line in enumerate(raw):
        m = BARE_INCLUDE.match(line)
        if not m:
            continue
        name = m.group(1)
        same = (folder + "/" + name) if folder else name
        if same in lib_files or name not in lib_files.names:
            continue
        if allowed(orig, idx, "include-prefix"):
            continue
        where = sorted(p for p in lib_files if p.rsplit("/", 1)[-1] == name)
        findings.append((rel, idx + 1, "include-prefix",
                         f'"{name}" is not in this folder: include it as "delegate-mq/{where[0]}"'
                         + (f" (or one of {len(where)} headers of that name)" if len(where) > 1 else "")
                         + " (skill dmq-library, 'Includes')"))


class LibFiles(set):
    """Library file paths relative to src/delegate-mq, plus their base names."""
    def __init__(self, paths):
        super().__init__(paths)
        self.names = {p.rsplit("/", 1)[-1] for p in paths}


def check_cpp_layout(rel, text, unity_text, findings):
    """Skill dmq-library, 'Library .cpp Files -- Self-Guarding'."""
    code, raw = strip_code(text)
    first = next((i for i, l in enumerate(code) if l.strip()), None)
    always_compiled = rel == "extras/util/Timer.cpp"
    if not always_compiled:
        # raw, not code: code has string contents blanked, include path and all
        if first is None or not re.match(r'#\s*include\s+"delegate-mq/delegate/DelegateSelect\.h"', raw[first].strip()):
            findings.append((rel, (first or 0) + 1, "cpp-guard",
                             'a library .cpp starts with #include "delegate-mq/delegate/DelegateSelect.h", then '
                             "#if <the condition Port.cmake uses> around the whole file"))
        elif not any(re.match(r"\s*#\s*if\b", l) for l in code[first + 1:first + 6]):
            findings.append((rel, first + 2, "cpp-guard",
                             "#if <condition> must follow the DelegateSelect.h include, around the whole file"))
    if ("delegate-mq/" + rel) not in unity_text:
        findings.append((rel, 1, "cpp-unity",
                         "every library .cpp is listed in src/DelegateMQ.cpp"))


def check_header_doc(rel, text, findings):
    """Every library header opens with a Doxygen file comment (`/// @file`), so
    the generated reference lists it and a reader sees what it's for. Raw text:
    the other rules strip comments."""
    if not re.search(r"(?m)^\s*///\s*@file\b", text):
        findings.append((rel, 1, "header-doc",
                         "a library header has a /// @file comment with a /// @brief after its "
                         "include guard (skill dmq-library, 'Doc Comments')"))


def main():
    if "--list" in sys.argv:
        for r in RULES:
            print(f"{r.name:18} {r.message}")
        print(f"{'cpp-guard':18} library .cpp files compile to nothing unless selected")
        print(f"{'cpp-unity':18} library .cpp files are listed in src/DelegateMQ.cpp")
        print(f"{'header-doc':18} library headers have a /// @file comment")
        return 0

    with open(UNITY, encoding="utf-8") as f:
        unity_text = f.read().replace("\\", "/")

    sources = []
    for dirpath, _, names in os.walk(LIB):
        for name in sorted(names):
            if name.endswith((".h", ".hpp", ".cpp", ".c")):
                sources.append(os.path.relpath(os.path.join(dirpath, name), LIB).replace("\\", "/"))
    lib_files = LibFiles(sources)

    # Positional arguments narrow the run to those library files. --write-baseline
    # always records the whole tree.
    only = None
    paths = [a for a in sys.argv[1:] if not a.startswith("--")]
    if paths and "--write-baseline" not in sys.argv:
        only = set()
        unknown = []
        for p in paths:
            # Relative to the current directory, else to the repository root.
            candidates = [os.path.abspath(p)] if os.path.isabs(p) else \
                [os.path.abspath(p), os.path.abspath(os.path.join(ROOT, p))]
            match = None
            for full in candidates:
                try:
                    rel = os.path.relpath(full, LIB).replace("\\", "/")
                except ValueError:      # another drive on Windows
                    continue
                if rel in sources:
                    match = rel
                    break
            if match:
                only.add(match)
            else:
                unknown.append(p)
        if unknown:
            # A run that checked nothing must not pass as clean.
            print("check_rules: not a library source file (src/delegate-mq/**/*.h, .hpp, .cpp, .c): "
                  + ", ".join(unknown))
            return 2

    findings = []
    files = 0
    for rel in sources:
        if only is not None and rel not in only:
            continue
        with open(os.path.join(LIB, rel), encoding="utf-8", errors="replace") as f:
            text = f.read()
        files += 1
        check_rules(rel, text, findings)
        check_bare_includes(rel, text, lib_files, findings)
        if rel.endswith(".cpp"):
            check_cpp_layout(rel, text, unity_text, findings)
        elif rel.endswith((".h", ".hpp")):
            check_header_doc(rel, text, findings)

    counts = {}
    for rel, _, rule, _ in findings:
        counts[(rel, rule)] = counts.get((rel, rule), 0) + 1

    if "--write-baseline" in sys.argv:
        with open(BASELINE, "w", encoding="utf-8", newline="\n") as f:
            f.write("# Findings that predate scripts/check_rules.py: <file> <rule> <count>.\n"
                    "# Lower a count when you fix one; never raise it. See check_rules.py.\n")
            for (rel, rule), n in sorted(counts.items()):
                f.write(f"{rel} {rule} {n}\n")
        print(f"check_rules: wrote {len(counts)} baseline entries to {os.path.relpath(BASELINE, ROOT)}")
        return 0

    baseline = {}
    if os.path.exists(BASELINE):
        with open(BASELINE, encoding="utf-8") as f:
            for line in f:
                parts = line.split("#", 1)[0].split()
                if len(parts) == 3:
                    baseline[(parts[0], parts[1])] = int(parts[2])

    gha = os.environ.get("GITHUB_ACTIONS") == "true"
    new = 0
    for rel, line, rule, msg in sorted(findings):
        known = counts[(rel, rule)] <= baseline.get((rel, rule), 0)
        tag = "baseline" if known else "NEW"
        print(f"src/delegate-mq/{rel}:{line}: [{rule}] ({tag}) {msg}")
        if not known:
            new += 1
            if gha:
                print(f"::error file=src/delegate-mq/{rel},line={line},title={rule}::{msg}")
    for key, n in sorted(baseline.items()):
        if only is not None and key[0] not in only:
            continue
        if counts.get(key, 0) < n:
            print(f"note: {key[0]} {key[1]}: {counts.get(key, 0)} finding(s), baseline {n}: "
                  f"lower it in {os.path.relpath(BASELINE, ROOT)}")
    print(f"check_rules: {files} files, {len(findings)} finding(s), {new} not in the baseline")
    return 1 if new else 0


if __name__ == "__main__":
    sys.exit(main())
