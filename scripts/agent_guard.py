#!/usr/bin/env python3
"""PreToolUse hook for every AI agent in this repo: an agent never runs a git or GitHub command
that can destroy work, history or privacy (CLAUDE.md, "Git"). A person running the command is
not affected: hooks see only agent tool calls.

The git rules (_git, _gh) split the command into words like a shell, find the real git or gh
subcommand (also behind env, sudo and the like, inside the string given to bash -c, cmd /c,
powershell -Command or iex, and inside $(...) or backticks), and block: force pushes, remote
deletes and mirror remotes, reset --hard or --merge, clean -f, rm -f or discarding the whole
working tree, dropping stashes, losing history (reflog expire, gc --prune, prune, filter-branch),
deleting, moving, renaming, rebasing or resetting develop or master, pulling or fast-forwarding
another branch into them, committing on them or pushing to them (they change only
through pull requests; the branch is the one checked out in the folder the command runs in:
the agent's folder, the folder git -C names, or the one a plain cd at the start of the line
moves to (git_danger says which); or the one a switch earlier in the same command line made.
One that cannot be known counts as develop: after git switch -, after any other cd, pushd,
popd or Set-Location (a second one, one to a variable, inside a subshell or after a switch),
or when git takes longer than LOOKUP_SECONDS; checkout <word> asks git whether the word is a branch. A
commit through GIT_DIR is left to GitHub's rulesets and CI), skipping git
hooks, a developer's own (--no-verify, commit -n,
another core.hooksPath), git aliases and settings that would hide one of these (-c alias.x=...,
GIT_CONFIG_* variables), and making the repository public, deleting it or anything else on
GitHub (gh ... delete), gh pr merge --admin, resetting a branch (gh repo sync --force, gh pr
checkout --force), syncing from another repository (gh repo sync --source), checking a pull request out
onto develop (gh pr checkout -b develop), or changing
GitHub through `gh api` or a `gh alias` (attaching an issue to a parent issue through the
sub_issues endpoint is allowed). gh pr checkout switches to a branch the guard can't know: a
commit or push after it in the same line counts as on develop. Long options count in the
shortened forms git accepts (--har for --hard). Escapes are read as each shell would:
backslash, backtick and caret removed; backslash kept as a Windows separator; caret kept as a
character (HEAD^). A variable set in the
same command line in bash's form (G=gh; "$G" api ...) is replaced by the value set before
each use; a line that would grow past BUDGET that way is blocked.

They guard against accidents, not an agent set on hiding a command: shell variables set in an
earlier command, aliases or config set in an earlier command, PowerShell's
`$env:GIT_CONFIG_*`, Start-Process, or a script file get through. The real barriers are the
repository's rulesets on GitHub (a pull request and green CI for develop and master) and the
person reviewing what an agent does. The person can still run any of these commands in their
own terminal (in Claude Code: `! <command>`).

  agent_guard.py          Claude Code (.claude/settings.json): exit 2 blocks, stderr is the reason
  agent_guard.py --agy    Antigravity (.agents/hooks.json): prints {"decision": "deny"}, or nothing

agy lets a command through when a workspace hook fails or prints something it cannot parse, so
in --agy mode an error prints a deny too. No objection prints nothing, which leaves the
session's own permission rules in charge. The checks must stay fast: a hook that times out lets
the command through in agy, so no regex here may backtrack badly, and a command nested too
deeply or too long to check (MAX_DEPTH, BUDGET) is blocked rather than checked slowly.

Tested by scripts/test_agent_guard.py (CI: rules.yml).
"""
import json
import os
import posixpath
import re
import shlex
import subprocess
import sys
import time

# Line continuations: \ in bash, ` in PowerShell, ^ in cmd.exe.
CONTINUATION = re.compile(r"[\\`^][ \t]*\r?\n")
NOT_TEXT = "Blocked by scripts/agent_guard.py: the command is not text; blocked to be safe."

MAIN_BRANCHES = {"develop", "master", "main"}
GIT_OPTS_WITH_VALUE = {"-C", "-c", "--git-dir", "--work-tree", "--namespace", "--config-env",
                       "--attr-source", "--super-prefix"}
FALSY = {"false", "no", "off", "0", ""}
# Programs that run the string they are given as a command line.
SHELLS = {"bash", "sh", "zsh", "dash", "ksh", "fish", "cmd", "powershell", "pwsh", "iex",
          "invoke-expression", "wsl", "eval"}
ASSIGNMENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*=")
GIT_CONFIG_ENV = re.compile(r"GIT_CONFIG_(PARAMETERS|COUNT|KEY_\d+|VALUE_\d+)=", re.I)
ESCAPES = re.compile(r"[\\`^]")         # bash, PowerShell and cmd.exe escapes inside a word
WINDOWS_ESCAPES = re.compile(r"[`^]")   # the same, with \ kept as a path separator
CARET_KEPT = re.compile(r"[\\`]")       # bash and PowerShell: ^ is a character (HEAD^)
SKIP_CHECKS = "skipping git hooks (a developer's own)"
MOVE_MAIN = "deleting, moving or resetting develop or master"
DISCARD = "discarding uncommitted changes, or moving develop or master"
MAIN_WORK = ("committing to or pushing develop or master; work goes in through a pull request "
             "(git switch -c feature/<topic>, commit there, push it, gh pr create --base develop)")
MAIN_PULL = ("bringing another branch into develop or master (on them, only git pull of the same "
             "branch from origin, or git merge --ff-only origin/<it>)")
# Subcommands that run the commit checks (hooks): --no-verify on another (git grep -e
# --no-verify) is only a word.
HOOKED = {"commit", "merge", "push", "pull", "am", "rebase", "cherry-pick", "revert", "checkout",
          "switch", "worktree", "clone", "commit-tree"}
_cwd: list = [None]     # the agent's folder, from the hook event
_from_hook = [False]    # running as the hook: a missing folder is then an unknown one
_branch: list = [None]  # the branch the command line is on so far; None: what git says
_looked_up: list = [None]  # what git said for this command line; None: not asked yet
_deadline = [0.0]      # when git lookups for this command line stop: then the branch is unknown
UNKNOWN = "?"           # a branch that cannot be known before the command runs
LOOKUP_SECONDS = 3      # the git lookup for one command line (agy lets a timed-out hook through)


def _git_says(*args):
    """git's output for `args` in the agent's folder; "" if it failed (no git, not a
    repository), UNKNOWN if it did not answer before the line's deadline."""
    left = _deadline[0] - time.monotonic() if _deadline[0] else LOOKUP_SECONDS
    if left <= 0 or (_cwd[0] is None and _from_hook[0]):
        return UNKNOWN                  # no folder in the hook event: not the hook's own folder
    try:
        out = subprocess.run(["git", *args], cwd=_cwd[0], capture_output=True, text=True, timeout=left)
    except subprocess.TimeoutExpired:
        return UNKNOWN
    except Exception:  # noqa: BLE001 - no git, no folder: nothing known
        return ""
    return out.stdout if out.returncode == 0 else ""


def current_branch() -> str:
    """The branch checked out in the agent's folder, lowercased; "" if none (not a repository,
    a detached HEAD), UNKNOWN if git does not answer in time."""
    # symbolic-ref, not rev-parse: it also names a branch with no commits yet.
    out = _git_says("symbolic-ref", "--short", "-q", "HEAD")
    return out if out == UNKNOWN else out.strip().lower()


def is_branch(name: str):
    """Does git know a branch `name`, here or on origin (checkout then makes a local one)? True,
    False, or UNKNOWN past the deadline. Exact names: for-each-ref alone also matches prefixes."""
    local, remote = f"refs/heads/{name}", f"refs/remotes/origin/{name}"
    out = _git_says("for-each-ref", "--format=%(refname)", local, remote)
    if out == UNKNOWN:
        return UNKNOWN
    return any(ref in (local, remote) for ref in out.splitlines())


# Folder changes. The guard follows only the plain ones (FOLLOW); any other, or one it cannot
# follow, leaves the line's folder unknown, so its branch counts as develop (_lost).
FOLLOW = {"cd", "pushd", "chdir", "set-location", "sl", "push-location"}
MOVES = FOLLOW | {"popd", "pop-location"}
SET_LOCATION_OPTS = {"-path", "-literalpath"}
# Words after which the next word is a command: a cd behind one runs only sometimes, or in a loop.
KEYWORDS = {"{", "}", "if", "then", "else", "elif", "do", "while", "until", "!", "builtin",
            "command", "time", "exec", "foreach", "for", "eval"}
_lost = [False]         # the line moved where the guard cannot follow: every branch is unknown
_switched = [False]     # the line ran a checkout or switch: a later folder change is not followed


def _resolve(word: str, base):
    """The existing folder `word` names from `base`, or None."""
    path = os.path.expanduser(word)
    drive = re.match(r"/([a-zA-Z])(?=/|$)", path)
    if os.name == "nt" and drive:
        path = drive[1] + ":/" + path[3:]           # Git Bash's /c/... is C:/...
    if not os.path.isabs(path):
        if base is None:
            return None
        path = os.path.join(base, path)
    return os.path.normpath(path) if os.path.isdir(path) else None


def _folder(word: str, base):
    """The folder `word` names from `base`, when it is certain before the command runs: it
    exists now and every shell reads the word the same way. None otherwise: a variable, cd -,
    a pattern, ~user, a network (\\\\server) or drive-relative (C:x) path, a folder not made yet."""
    if (not word or word == "-" or re.search(r"[$`%*?\[{]", word) or word.startswith(("\\\\", "//"))
            or re.match(r"[A-Za-z]:(?![\\/])", word)
            or (word.startswith("~") and word != "~" and not word.startswith(("~/", "~\\")))):
        return None
    if os.name == "nt" and word.startswith(("/", "\\")) and not re.match(r"/[a-zA-Z](?=/|$)", word):
        return None                     # /x without a drive: Git Bash and Windows read it apart
    folder = _resolve(word, base)
    if folder and os.name == "nt" and "\\" in word:
        # bash reads ..\x as ..x: when that is another folder too, the folder is not certain.
        other = _resolve(ESCAPES.sub("", word), base)
        if other and other != folder:
            return None
    return folder


def _move(words):
    """(program, its arguments, not plain) for a cd, pushd, popd or Set-Location; None for any
    other command. Not plain: behind a keyword or a {, or escaped (c\\d), so never followed."""
    first = next((k for k, w in enumerate(words) if not ASSIGNMENT.match(w)), None)
    at_command = True                   # is words[k] where a shell looks for a command?
    for k in range(first if first is not None else len(words), len(words)):
        w = words[k]
        plain = ESCAPES.sub("", w)
        # As written first: Microsoft.PowerShell.Management\Set-Location is a path, not an escape.
        program = _program(w) if _program(w) in MOVES else _program(plain)
        if (at_command or plain.startswith("{")) and program in MOVES:
            # FOO=1 cd x: PowerShell fails on it and goes on at home after ;
            return program, words[k + 1:], k != 0 or plain != w or plain.startswith("{")
        if plain.lower() in KEYWORDS or plain.endswith("{"):
            at_command = True           # if cd, then cd, { cd, ForEach-Object { cd
        elif not (at_command and k != first and (w.startswith("-") or ASSIGNMENT.match(w))):
            at_command = False          # command -p cd, then X=1 cd: still before the command
    return None


def _follow(program, args):
    """The folder a plain `cd <folder>` (pushd, Set-Location [-Path]) moves to, or None."""
    if program not in FOLLOW:
        return None
    if len(args) == 2 and args[0].lower() in SET_LOCATION_OPTS:
        args = args[1:]
    if len(args) != 1 or args[0].startswith("-"):
        return None                                 # cd, cd -P x, cd /d x, -Path:x
    return _folder(args[0], _cwd[0])


def _checked_out() -> str:
    """current_branch(), asked once per command line."""
    if _looked_up[0] is None:
        _looked_up[0] = current_branch()
    return _looked_up[0]


def _on_main() -> bool:
    """Is the line on develop or master (or on a branch that cannot be known)?"""
    if _lost[0]:
        return True
    if _branch[0] is None:
        _branch[0] = _checked_out()
    return _branch[0] in MAIN_BRANCHES or _branch[0] == UNKNOWN


HEREDOC = "<<heredoc>>"
HEREDOC_START = re.compile(r"<<(-?)\s*(['\"]?)([A-Za-z_][\w.-]*)\2")


def _open_quote(text: str, quote=None):
    """The quote left open at the end of `text` (' or "), or None, starting inside `quote`.
    No escapes: like the lexer. Jumps from quote to quote, so linear and fast."""
    k = 0
    while True:
        if quote:
            k = text.find(quote, k)
            if k < 0:
                return quote
            quote, k = None, k + 1
        else:
            m = QUOTE.search(text, k)
            if not m:
                return None
            quote, k = m.group(), m.end()


QUOTE = re.compile(r"['\"]")


def _lines(text: str, quotes: bool = True):
    """(code, a command line) and (HEREDOC, its text), in order. With quotes, a line whose quote
    stays open goes on to the line that closes it (git commit -m "a<newline>b" --no-verify is
    one command); a quote that never closes is an apostrophe in text (Don't): one line, as
    typed. Without, each line alone: an apostrophe in a # comment opens no quote there, so
    git_danger reads a line both ways."""
    lines = text.splitlines()
    # Each line's quote state is found once, carried as lines are joined. Joining stops when the
    # quote never closes, and past a work limit (several stray quotes, each scanning to the end):
    # the hook must stay fast, and the line-alone reading checks the rest anyway.
    i, work = 0, 0
    while i < len(lines):
        line, j = lines[i], i
        quote = _open_quote(line)
        if quotes and quote and work < 4 * len(text):
            part = [line]
            while quote and j + 1 < len(lines):
                j += 1
                part.append(lines[j])
                work += len(lines[j]) + 1
                quote = _open_quote(lines[j], quote)
            line = "\n".join(part)
        if quote:
            line, j = lines[i], i
        yield "code", line
        i = j + 1
        # Heredocs started outside quotes: their text follows, up to the closing word.
        for dash, _, end in _heredocs(line):
            body = []
            while i < len(lines) and (lines[i].lstrip("\t") if dash else lines[i]) != end:
                body.append(lines[i])
                i += 1
            i += 1
            yield HEREDOC, "\n".join(body)


def _heredocs(line: str):
    """The heredocs a command line starts (<<EOF, <<-'EOF'), outside quotes; not <<<."""
    found, quote, k = [], None, 0
    while k < len(line):
        c = line[k]
        if quote:
            quote = None if c == quote else quote
        elif c in "'\"":
            quote = c
        elif line.startswith("<<", k) and not line.startswith("<<<", k):
            m = HEREDOC_START.match(line, k)
            if m:
                found.append(m.groups())
                k = m.end()
                continue
        k += 1
    return found


def _readings(command: str):
    """The ways a shell may read the line, as (join, quotes) for _commands: \\ ` ^ before a
    newline continues the line in one shell only; a quote over several lines may be a quote,
    or an apostrophe in a comment. git_danger checks each and blocks if any reading blocks."""
    joins = (True, False) if CONTINUATION.search(command) else (True,)
    quotes = (True, False) if "\n" in command and ("'" in command or '"' in command) else (True,)
    return [(j, q) for j in joins for q in quotes]


def _commands(command: str, join: bool = True, quotes: bool = True):
    """Each simple command in a command line, as a list of words.

    Split like a shell: quotes group words, ; & | ( ) separate commands, a line is a command.
    Backslashes are kept (Windows paths). With join, line continuations join lines first.
    Separators come as one-word lists too: ["("], [")"], ["&&"], [";"] (also a line's end).
    A heredoc's text comes as [HEREDOC, text]: it may be a script (bash <<EOF), so it is
    checked, but as a command of its own (git_danger).
    """
    for kind, line in _lines(CONTINUATION.sub("", command) if join else command, quotes):
        if kind == HEREDOC:
            yield [HEREDOC, line]
            continue
        try:
            lex = shlex.shlex(line, posix=True, punctuation_chars=True)
            lex.whitespace_split = True
            lex.escape = ""
            lex.commenters = ""                     # a # inside a word (--grep=#12) is no comment
            words = list(lex)
        except ValueError:                          # unbalanced quotes: split on spaces and separators
            words = re.findall(r"[;&|()<>]+|[^\s;&|()<>]+", re.sub(r"[\"']", "", line))
        cmd, target = [], False
        for w in words:
            if target:                              # the file a redirection names
                target = False
            elif w and set(w) <= set(";&|()<>"):
                if set(w) & set("<>") and not set(w) & set("()"):
                    # 2>/dev/null, >&, <<<: the command goes on after it (git push 2>&1 --force)
                    if cmd and cmd[-1].isdigit():
                        cmd.pop()
                    target = True
                    continue
                if cmd:
                    yield cmd
                cmd = []
                # &&( or )|| in one word: each separator in order, a subshell's ( and ) alone.
                yield from ([p] for p in re.findall(r"[()]|[^()]+", w))
            else:
                cmd.append(w)
        if cmd:
            yield cmd
        yield [";"]


def _program(word: str) -> str:
    if "=" in word:                     # an environment assignment (GIT_DIR=/x/git), not a program
        return ""
    name = re.split(r"[\\/]", word.strip("{}"))[-1].lower()
    return re.sub(r"\.(exe|cmd|bat)$", "", name)


def _prog(word: str) -> str:
    """The program a word names; `g\\it`, `git^` or a backtick-quoted `git` too."""
    name = _program(word)
    return name if name in ("git", "gh") or name in SHELLS else _program(ESCAPES.sub("", word))


def _long(given, *names) -> bool:
    """Is one of these long options given, in full or shortened as git allows (--har, --f)?
    For an option that blocks: a shortened one counts. For one that allows, use _exact."""
    return any(o == n or (len(o) >= 3 and n.startswith(o)) for o in given for n in names)


def _exact(given, *names) -> bool:
    """Is one of these long options given in full? An option that lets a command through must
    be the one meant: --ff is not --ff-only."""
    return any(o in given for o in names)


# Short options that take a value, per subcommand: in -m"-note" or -m -note the value is not
# a cluster of flags, and not a word either (git stash -m drop is not git stash drop).
VALUED = {"commit": "mFcCt", "checkout": "bB", "switch": "cC", "push": "o", "stash": "m",
          "tag": "mF", "merge": "mF", "restore": "s", "clean": "e", "update-ref": "m",
          "rebase": "xsX"}
# Long options that take a value in the next word, per subcommand (commit --message "-n x").
LONG_VALUED = {
    "commit": ("--message", "--file", "--reuse-message", "--reedit-message", "--template",
               "--author", "--date", "--fixup", "--squash", "--trailer", "--cleanup"),
    "stash": ("--message",), "tag": ("--message", "--file"), "merge": ("--message", "--file"),
    "switch": ("--force-create", "--create", "--orphan"), "checkout": ("--orphan",),
    "restore": ("--source",), "fetch": ("--refmap",),
    "rebase": ("--exec", "--onto", "--strategy", "--strategy-option"),
    "push": ("--push-option", "--repo", "--receive-pack", "--exec"),
}
# Short options whose value can only be attached (commit -uno, -S<key>): the rest is the value.
OPTIONAL = {"commit": "uS"}


def _options(args, valued="", optional="", long_valued=()):
    """(long options, short option letters, other words, option values); case kept, as -f and
    -F differ. Values are keyed by letter, or by long name (the full name for long_valued)."""
    long, short, words, values = set(), set(), [], {}
    i = 0
    while i < len(args):
        a = args[i]
        i += 1
        if a == "--":
            words += args[i:]
            break
        if a.startswith("--"):
            name, eq, value = a.partition("=")
            long.add(name)
            full = next((n for n in long_valued if _long({name}, n)), None)
            if not eq and full and i < len(args):
                value, eq = args[i], "="
                i += 1
            if eq:
                values.setdefault(full or name, []).append(value)
        elif a.startswith("-") and len(a) > 1 and a[1].isalpha():
            for k, letter in enumerate(a[1:], 1):
                if letter in valued:
                    short.add(letter)
                    value = None
                    if a[k + 1:]:
                        value = a[k + 1:]                   # -bfeature/x, -m"done"
                    elif i < len(args):
                        value = args[i]                     # -m "-note"
                        i += 1
                    if value is not None:
                        values.setdefault(letter, []).append(value)
                    break
                if letter in optional:
                    short.add(letter)
                    break
                if not letter.isalpha():                # -1, -n5: a count, not flags
                    break
                short.add(letter)
        else:
            words.append(a)
    return long, short, words, values


def _whole_tree(word: str) -> bool:
    """Does this pathspec name the whole working tree (., ./, .\\, :/, src/.., ./*)?"""
    path, magic = word.replace("\\", "/"), False
    for prefix in (":(top)", ":/"):
        if path.startswith(prefix):
            path, magic = path[len(prefix):], True
            break
    if not path:
        return magic
    norm = posixpath.normpath(path)
    return norm in (".", "*", "**") or all(part == ".." for part in norm.split("/"))


def _config_danger(key: str, value: str, unknown: bool = False):
    """What is dangerous about setting git config `key` to `value` (unknown: from a variable)."""
    if key == "core.hookspath":         # no shared hooks folder here: any value skips a developer's
        return SKIP_CHECKS
    if key.startswith("alias."):
        return "a git alias (it can hide any command)"
    if key == "clean.requireforce" and (unknown or value in FALSY):
        return "git clean -f"
    if key.startswith("remote.") and key.endswith((".mirror", ".push")):
        return "a force push or a remote delete"
    return None


def _switched_to(sub, long, short, values, words, rest):
    """The branch a checkout or switch leaves the line on, as far as it can be known before it
    runs; the branch it was on when it switches nothing (git checkout <file>)."""
    made = (values.get("b", []) + values.get("B", []) + values.get("c", []) + values.get("C", [])
            + values.get("--create", []) + values.get("--force-create", []) + values.get("--orphan", []))
    if made:
        return made[-1].lower()
    if _exact(long, "--detach") or "d" in short:
        return ""                                   # no branch: nothing to protect
    current = _branch[0] if _branch[0] is not None else _checked_out()
    paths = rest[rest.index("--") + 1:] if "--" in rest else []
    if not words or (sub == "checkout" and (paths or len(words) > 1)):
        return current                              # checkout <branch> -- <file>: files only
    target = words[0]                               # switch develop --, checkout develop --: a switch
    if target == "-" or target.startswith("@{"):
        return UNKNOWN                              # the branch before (@{-1}): only git knows
    if "t" in short or _long(long, "--track"):
        # origin/develop, remotes/origin/develop, refs/remotes/origin/develop: a local develop
        return target.lower().removeprefix("refs/").removeprefix("remotes/").split("/", 1)[-1]
    if target.lower() in ("head", "@"):
        return current                              # the branch it is on: no switch
    if sub == "checkout" and target.lower() not in MAIN_BRANCHES:
        # A branch git knows, or else a file to restore (even a deleted one).
        known = is_branch(target)
        if known == UNKNOWN:
            return UNKNOWN
        if not known:
            return current
    return target.lower()


def _git(args, depth=0):
    """What is dangerous about `git <args>`, or None."""
    folders, kept, i = [], [], 0
    for j in _folder_options(args):
        kept += args[i:j - 1]
        folders.append(args[j])
        i = j + 1
    kept += args[i:_subcommand_at(args)]
    i = _subcommand_at(args)
    if not folders:
        return _git_here(args, depth)
    # git -C <dir>: this one command runs there, so its branch is that folder's; when the
    # folder or its branch cannot be known (a switch earlier in the line), it counts as develop.
    saved, switched = (_branch[0], _cwd[0], _looked_up[0]), _switched[0]
    _switched[0] = False
    try:
        folder = _cwd[0]
        for word in folders:            # -C a -C b is a/b
            folder = _folder(word, folder)
            if folder is None:
                break
        if folder and not _lost[0] and not switched:
            _cwd[0], _branch[0], _looked_up[0] = folder, None, None
        else:
            _branch[0] = UNKNOWN
        return _git_here(kept + args[i:], depth)
    finally:
        did_switch = _switched[0]
        _branch[0], _cwd[0], _looked_up[0] = saved
        _switched[0] = switched or did_switch
        if did_switch:
            # It switched there, maybe this same repository: every branch is unknown now. The
            # branch mark outlasts the end of a $(...) or subshell (_leave keeps UNKNOWN).
            _lost[0], _branch[0] = True, UNKNOWN


def _subcommand_at(args) -> int:
    """Where git's subcommand is, after its own options."""
    i = 0
    while i < len(args) and args[i].startswith("-"):
        i += 2 if args[i] in GIT_OPTS_WITH_VALUE and i + 1 < len(args) else 1
    return i


def _folder_options(args):
    """The places of git's own -C values (before the subcommand), in order."""
    i = 0
    while i < len(args) and args[i].startswith("-"):
        if args[i] in GIT_OPTS_WITH_VALUE and i + 1 < len(args):
            if args[i] == "-C":
                yield i + 1
            i += 2
        else:
            i += 1


def _git_here(args, depth=0):
    """What is dangerous about `git <args>` (no -C), or None."""
    configs, i = [], 0          # (key, value, value unknown)
    while i < len(args) and args[i].startswith("-"):
        opt = args[i]
        name, eq, value = opt.partition("=")
        if opt == "-c" and i + 1 < len(args):
            key, _, val = args[i + 1].lower().partition("=")
            configs.append((key, val, False))
            i += 2
        elif name == "--config-env":
            spec = value if eq else (args[i + 1] if i + 1 < len(args) else "")
            configs.append((spec.lower().partition("=")[0], "", True))
            i += 1 if eq else 2
        elif opt in GIT_OPTS_WITH_VALUE and i + 1 < len(args):
            i += 2
        elif opt.startswith("-c") and len(opt) > 2:     # -ccore.hooksPath=x
            key, _, val = opt[2:].lower().partition("=")
            configs.append((key, val, False))
            i += 1
        else:
            i += 1
    for key, value, unknown in configs:
        what = _config_danger(key, value, unknown)
        if what:
            return what
    if i >= len(args):
        return None
    sub, rest = args[i].lower(), args[i + 1:]
    long, short, words, values = _options(rest, VALUED.get(sub, ""), OPTIONAL.get(sub, ""),
                                          LONG_VALUED.get(sub, ()))
    lowered = [w.lower() for w in words]
    main = MAIN_BRANCHES & set(lowered)
    whole = any(_whole_tree(w) for w in words)

    if sub in HOOKED and _long(long, "--no-verify"):     # git grep -e --no-verify only searches
        return SKIP_CHECKS
    if sub == "commit" and "n" in short:
        return SKIP_CHECKS
    if sub == "config":
        return _git_config(rest, long, short)
    # Commands git runs itself: submodule foreach <command>, rebase -x / --exec <command>.
    inner = values.get("x", []) + values.get("--exec", [])
    if sub == "submodule" and "foreach" in rest:
        inner.append(" ".join(rest[rest.index("foreach") + 1:]))
    for command in inner:
        what = _nested(command, depth)
        if what:
            return what
    if sub == "push" and (_long(long, "--force", "--force-with-lease", "--force-if-includes",
                                "--mirror", "--delete", "--prune") or {"f", "d"} & short
                          or any(w.startswith(("+", ":")) for w in words)):
        return "a force push or a remote delete"
    # Work reaches develop and master only through a pull request.
    if sub == "push":
        if _long(long, "--all", "--branches"):
            return MAIN_WORK
        specs = lowered[1:]                     # after the remote
        # git push, git push -u origin: the current branch; --tags alone pushes only tags.
        if not specs and not _exact(long, "--tags") and _on_main():
            return MAIN_WORK
        for spec in specs:
            # refs/heads/develop, heads/develop and develop all name the branch; a pattern
            # (refs/heads/*) may cover it; HEAD and @ are the current branch, @{-1} one before.
            # Other refs/ (refs/tags/*) are no branch.
            target = spec.rsplit(":", 1)[-1]
            if target.startswith("refs/") and not target.startswith("refs/heads/"):
                continue
            target = target.removeprefix("refs/").removeprefix("heads/")
            if (target in MAIN_BRANCHES or "*" in target or target.startswith("@{")
                    or (target in ("head", "@") and _on_main())):
                return MAIN_WORK
    # Leaving a half-done cherry-pick, revert, am, merge or rebase makes no commit; --skip and
    # --continue go on and do.
    stopping = sub != "commit" and _exact(long, "--abort", "--quit")
    if ((sub in ("commit", "cherry-pick", "revert", "am") and not stopping)
            or (sub == "merge" and not stopping and not _exact(long, "--ff-only"))) and _on_main():
        return MAIN_WORK
    if sub == "merge" and _exact(long, "--ff-only") and _on_main() and not _upstream_only(lowered):
        return MAIN_PULL
    if sub == "pull" and _on_main() and (
            "r" in short or _long(long, "--no-ff") or _rebasing(rest)
            or (lowered[1:] and lowered[0] != "origin")         # git pull fork develop
            or not _upstream_only(lowered[1:], ref=True)):
        return MAIN_PULL
    if sub == "rebase" and not stopping:
        # The branch it rebases: the one named after the base (git rebase x develop; with
        # --root, the only word), else the current one.
        named = lowered[0:1] if _long(long, "--root") else lowered[1:2]
        if MAIN_BRANCHES & set(named) or (not named and _on_main()):
            return MOVE_MAIN
    if sub in ("checkout", "switch"):
        _switched[0] = True
        if not whole:
            _branch[0] = _switched_to(sub, long, short, values, words, rest)
    if sub == "reset" and _long(long, "--hard", "--merge"):
        return "git reset --hard"
    if sub == "reset" and _on_main() and _moves_head(long, words, rest):
        return MOVE_MAIN
    if sub == "clean":
        dry = ("n" in short or _exact(long, "--dry-run")) and not _long(long, "--no-dry-run")
        if ("f" in short or _long(long, "--force")) and not dry:
            return "git clean -f"
    if sub == "checkout":
        created = {v.lower() for v in values.get("B", [])}
        if "f" in short or _long(long, "--force") or whole or MAIN_BRANCHES & created:
            return DISCARD
    if sub == "switch":
        if "f" in short or _long(long, "--force", "--discard-changes"):
            return DISCARD
        created = values.get("C", []) + values.get("--force-create", [])
        if MAIN_BRANCHES & {c.lower() for c in created}:
            return DISCARD
    if sub == "restore" and whole:
        staged = ("S" in short or _exact(long, "--staged")) and not _long(long, "--no-staged")
        worktree = "W" in short or _long(long, "--worktree")
        if worktree or not staged:
            return "discarding every uncommitted change"
    if sub == "rm" and ("f" in short or _long(long, "--force")) and whole:
        return "discarding every uncommitted change"
    if (sub == "reflog" and lowered[:1] in (["expire"], ["delete"])) or sub in (
            "prune", "filter-branch", "filter-repo") or (sub == "gc" and _long(long, "--prune")):
        return "losing history for good (reflog expire, prune, filter-branch)"
    if sub == "remote" and _long(long, "--mirror"):
        return "a mirror remote (a later git push would force and delete)"
    if sub == "stash" and lowered[:1] and lowered[0] in ("drop", "clear"):
        return "dropping stashed work"
    if sub == "branch" and main:
        if {"d", "D", "m", "M"} & short or _long(long, "--delete", "--move"):
            return MOVE_MAIN
        if ({"c", "C"} & short or _long(long, "--copy")) and lowered[-1] in MAIN_BRANCHES:
            return MOVE_MAIN            # copying over develop; copying develop to a new branch is fine
        if ("f" in short or _long(long, "--force")) and lowered[0] in MAIN_BRANCHES:
            return MOVE_MAIN            # branch -f develop <x>; branch -f feature/x develop is fine
    if (sub == "branch" and len(words) == 1 and ({"m", "M"} & short or _long(long, "--move"))
            and _on_main()):
        return MOVE_MAIN                # branch -m <new name> renames the current branch
    if sub == "update-ref" and (_long(long, "--stdin")
                                or MAIN_BRANCHES & {w.removeprefix("refs/heads/") for w in lowered[:1]}
                                or (lowered[:1] in (["head"], ["@"]) and not _exact(long, "--no-deref")
                                    and _on_main())):
        return MOVE_MAIN
    if sub == "fetch":
        forced = "f" in short or _long(long, "--force")
        for w in lowered + [v.lower() for v in values.get("--refmap", [])]:
            target = re.fullmatch(r"(\+?)[^:]*:(.+)", w)
            if not target or (target[2].startswith("refs/") and not target[2].startswith("refs/heads/")):
                continue                        # refs/remotes/origin/*: no branch of ours
            into = target[2].removeprefix("refs/").removeprefix("heads/")    # heads/develop too
            if (into in MAIN_BRANCHES or "*" in into) and (target[1] or forced):
                return MOVE_MAIN
            source = w.lstrip("+").split(":", 1)[0].removeprefix("refs/").removeprefix("heads/")
            if into in MAIN_BRANCHES and source != into:
                return MOVE_MAIN                # fetch origin feature/x:develop fast-forwards develop
    return None


def _rebasing(rest) -> bool:
    """Does git pull rebase (--rebase, --rebase=merges; not --rebase=false, --no-rebase)?"""
    for a in rest:
        name, eq, value = a.partition("=")
        if name.startswith("--") and _long({name}, "--rebase") and not (eq and value.lower() in FALSY):
            return True
    return False


def _upstream_only(refs, ref=False) -> bool:
    """On develop or master, do `refs` (git merge --ff-only's, or git pull's after the remote
    with ref=True) bring only that same branch from origin? Nothing given counts: the upstream."""
    branch = _branch[0]
    if branch not in MAIN_BRANCHES:
        return not refs                 # the branch can't be known: only a bare pull or merge
    same = ({branch, f"refs/heads/{branch}"} if ref else
            {f"origin/{branch}", f"refs/remotes/origin/{branch}", "@{u}", "@{upstream}",
             f"{branch}@{{u}}", f"{branch}@{{upstream}}"})     # not FETCH_HEAD: any fetch
    return all(r.rsplit(":", 1)[0] in same for r in refs)


def _moves_head(long, words, rest) -> bool:
    """Does this git reset move the branch (reset HEAD~1, --soft x), not just unstage files
    (git reset, reset -- a.py, reset HEAD a.py, reset --soft HEAD, reset a.py)?"""
    if not words or (len(words) == 1 and words[0].lower() in ("head", "@")):
        return False                    # to HEAD itself: nothing moves
    if _long(long, "--soft", "--mixed", "--keep", "--hard", "--merge"):
        return True
    if "--" in rest:
        return False                    # reset [<commit>] -- <files>: files only
    first = words[0]
    if first.lower() in ("head", "@"):
        return False
    # A file to unstage: it exists, or git has it staged (a git rm to undo, a *.py pattern).
    # Anything else is a commit to move to.
    if _cwd[0] and os.path.exists(os.path.join(_cwd[0], first)):
        return False
    staged = _git_says("diff", "--cached", "--name-only", "--", first)
    return staged == UNKNOWN or not staged.strip()


CONFIG_VALUED = ("--file", "--blob", "--default", "--type", "--comment", "--value")


def _git_config(rest, long, short):
    """What is dangerous about `git config <rest>`, or None."""
    # Drop option values (-f .git/config) so they are not read as the key; after -- every
    # word is a plain argument, even one starting with -.
    kept, options, skip, plain = [], set(), False, False
    for w in rest:
        if skip:
            skip = False
        elif not plain and w == "--":
            plain = True
        elif not plain and (w == "-f" or (w.startswith("--") and "=" not in w
                                          and _long({w}, *CONFIG_VALUED))):
            skip = True
        else:
            if not plain and w.startswith("-"):
                options.add(len(kept))
            kept.append(w)
    rest = kept
    lowered = [w.lower() for w in rest]
    if (_long(long, "--remove-section", "--rename-section")
            or lowered[:1] in (["remove-section"], ["rename-section"])) and "core" in lowered:
        return SKIP_CHECKS
    if (_exact(long, "--get", "--get-all", "--get-regexp", "--list") or "l" in short
            or lowered[:1] in (["get"], ["list"])):
        return None
    at = next((k for k, w in enumerate(lowered)
               if "." in w and k not in options and w not in ("set", "unset")), None)
    if at is None:
        return None
    key = lowered[at]
    # Prefix match: unsetting core.hooksPath is blocked (--unse too); unsetting others is harmless.
    if _long(long, "--unset", "--unset-all") or lowered[:1] == ["unset"]:
        return SKIP_CHECKS if key == "core.hookspath" else None
    value = next((w for k, w in enumerate(rest) if k > at and k not in options), None)
    return None if value is None else _config_danger(key, value.lower())


# gh api options that take a value: short letters and long names.
GH_VALUED = "XHfFqtp"
SUB_ISSUES = re.compile(
    r"repos/(?:[\w.-]+|\{owner\})/(?:[\w.-]+|\{repo\})/issues/\d+/sub_issues(?:/priority)?")
GH_LONG_VALUED = {"--method", "--header", "--field", "--raw-field", "--jq", "--template",
                  "--preview", "--input", "--cache", "--hostname"}


def _gh_api(args):
    """What is dangerous about `gh api <args>`, or None: anything but a GET, or a GraphQL query
    that is a mutation."""
    method, fields, path, has_input = None, [], None, False
    i = 0
    while i < len(args):
        a = args[i]
        i += 1
        if a.startswith("--"):
            name, eq, value = a.partition("=")
            if name in GH_LONG_VALUED:
                if not eq:
                    value = args[i] if i < len(args) else ""
                    i += 1
                if name == "--method":
                    method = value.upper()
                elif name in ("--field", "--raw-field"):
                    fields.append(value)
                elif name == "--input":
                    has_input = True
        elif a.startswith("-") and len(a) > 1:
            for k, letter in enumerate(a[1:], 1):       # -sX DELETE: flags cluster
                if letter in GH_VALUED:
                    value = a[k + 1:]
                    if not value:
                        value = args[i] if i < len(args) else ""
                        i += 1
                    value = value.removeprefix("=")     # -X=DELETE
                    if letter == "X":
                        method = value.upper()
                    elif letter in "fF":
                        fields.append(value)
                    break
        elif path is None:
            path = a
    if (path or "").strip("/").lower() == "graphql":
        queries = [f.split("=", 1)[1] for f in fields if f.lower().startswith("query=")]
        if has_input or any(
                MUTATION.search(q) or q.lstrip().startswith("@") or "$(" in q
                for q in queries):
            return "a gh api call that changes GitHub (only lookups are allowed)"
        return None
    method = method or ("POST" if fields or has_input else "GET")
    if method in ("POST", "PATCH") and SUB_ISSUES.fullmatch((path or "").strip("/").lower()):
        return None                     # attaching an issue to a parent issue, or reordering
    if method in ("POST", "PATCH") and "/sub_issues" in (path or "").lower():
        # the one write that is allowed, written so it cannot be checked (a variable, a loop)
        return ("a gh api call that changes GitHub; attaching an issue to a parent issue is allowed, "
                "but only with its number written out (repos/OWNER/REPO/issues/12/sub_issues), "
                "not a variable: run one command per issue")
    if method not in ("GET", "HEAD"):
        return "a gh api call that changes GitHub (only GET lookups are allowed)"
    return None


GH_GLOBAL_VALUED = {"-R", "--repo", "-e", "--env", "-o", "--org", "-a", "--app", "-u", "--user"}


def _gh(args):
    """What is dangerous about `gh <args>`, or None."""
    # The values of options that come before the subcommand's own words (gh secret -e prod delete).
    words = [a.lower() for k, a in enumerate(args) if not a.startswith("-")
             and not (k and args[k - 1] in GH_GLOBAL_VALUED)]
    if words[:2] == ["repo", "edit"] and any(a.startswith("--visibility") for a in args):
        return "changing the repository's visibility"
    if words[:2] in (["repo", "delete"], ["repo", "archive"], ["repo", "rename"]):
        return "deleting, archiving or renaming the repository"
    if words[:2] in (["alias", "set"], ["alias", "import"]):
        return "a gh alias (it can hide any command)"
    if args[:1] == ["api"]:
        return _gh_api(args[1:])
    # gh issue / release / run / secret ... delete, release delete-asset, repo deploy-key delete
    if any(w == "delete" or w.startswith("delete-") or w.endswith("-delete") for w in words[1:2]) or (
            words[:1] == ["repo"] and words[2:3] == ["delete"]):
        return "deleting something on GitHub"
    if words[:2] == ["pr", "merge"] and any(
            a == "--admin" or (a.startswith("--admin=") and a[8:].lower() not in FALSY) for a in args):
        return "merging past the branch rules (gh pr merge --admin)"
    # Both reset a branch, losing its commits: repo sync on GitHub or here, pr checkout here.
    forced = _gh_flag(args, "--force", "f")
    if words[:2] == ["repo", "sync"]:
        if forced:
            return "resetting a branch (gh repo sync --force)"
        # From another repository: gh's form of git pull fork develop. Without --source it
        # fast-forwards from origin, like a plain git pull.
        if _gh_values(args, "--source", "s"):
            return MAIN_PULL
    if words[:2] == ["pr", "checkout"]:
        if forced:
            return "resetting a local branch (gh pr checkout --force)"
        # -b develop moves local develop onto the pull request's commits: gh's form of
        # git fetch origin feature/x:develop. Every value counts: gh keeps the last.
        if any(v.lower().removeprefix("refs/").removeprefix("heads/") in MAIN_BRANCHES
               for v in _gh_values(args, "--branch", "b")):
            return MAIN_PULL
        # It switches to the pull request's branch, which may be develop (a release PR).
        _branch[0], _switched[0] = UNKNOWN, True
    return None


def _gh_flag(args, name, letter) -> bool:
    """Is gh's boolean option set (--force, --forc, --force=true, -f in a group like -fb x)?
    Short groups end at a letter that takes a value (-bfix is -b fix)."""
    for a in args:
        if a.startswith("--"):
            opt, eq, value = a.partition("=")
            if _long({opt}, name) and not (eq and value.lower() in FALSY):
                return True
        elif a.startswith("-"):
            for c in a[1:]:
                if c == letter:
                    return True
                if c in GH_SHORT_VALUED:
                    break
    return False


def _gh_values(args, name, letter) -> list:
    """Every value given to gh's option (--source x, --source=x, -s x, -sx, -s=x, -fs x)."""
    values, k = [], 0
    while k < len(args):
        a, k = args[k], k + 1
        nxt = args[k] if k < len(args) else ""
        if a.startswith("--"):
            opt, eq, value = a.partition("=")
            if _long({opt}, name):
                values.append(value if eq else nxt)
                k += not eq
        elif a.startswith("-"):
            for i, c in enumerate(a[1:], 2):
                if c == letter:
                    values.append(a[i:].removeprefix("=") or nxt)
                    k += not a[i:]
                if c in GH_SHORT_VALUED:
                    break
    return values


GH_SHORT_VALUED = set("bsRBe")      # gh options whose value may follow the letter (-bfix)


GIT_REASON = (
    "Blocked by scripts/agent_guard.py: {what}. It can destroy work, history or privacy that is not "
    "the agent's to lose (CLAUDE.md, \"Git\"). Ask the person: if they want "
    "it, they run it in their own terminal (in Claude Code: ! <command>). If the words are only "
    "text you are writing (a commit message, a doc), write it with the file tools, commit with -F."
)


# Programs that run the program named after them (and their options): sudo bash -c "...".
WRAPPERS = {"env", "sudo", "doas", "command", "builtin", "exec", "nohup", "timeout", "time",
            "nice", "ionice", "stdbuf", "xargs", "chronic", "call", "start", "su", "runas",
            "winpty", "flock", "setsid"}


def _shell_at(words, progs, first):
    """Where a shell runs in this command, or None: the program (bash -c), any word after a
    wrapper (sudo -u x /bin/sh -c, find -exec bash -c), or a shell's bare name anywhere (if
    bash -c, winpty bash -c). Not a path in another program's words (rg src/cmd -e ...)."""
    program = first                     # if /bin/bash -c, { /bin/sh -c: after the keywords
    while program + 1 < len(words) and words[program].lower() in KEYWORDS:
        program += 1
    wrapped = (_program(words[program]) in WRAPPERS
               or any(w in ("-exec", "-execdir", "-ok") for w in words))
    for k in range(first, len(words)):
        if progs[k] in SHELLS and (k == program or wrapped or not re.search(r"[\\/]", words[k])):
            return k
    return None


def _danger_in(words, depth):
    first = next((k for k, w in enumerate(words) if not ASSIGNMENT.match(w)), None)
    if first is None:
        return None
    progs = [_prog(w) for w in words]
    # git as the program: only that one. Behind another program (env -C x git ..., sudo,
    # xargs): every git or gh word, since the wrapper's own options may look like one.
    if progs[first] in ("git", "gh"):
        candidates = [first]
    else:
        # At most a few: each is parsed with all the words after it.
        candidates = [k for k in range(first + 1, len(words)) if progs[k] in ("git", "gh")][:8]
    for k in candidates:
        if progs[k] == "git" and any(GIT_CONFIG_ENV.match(w) for w in words[:k]):
            return "git settings from GIT_CONFIG_* variables"
        # Escapes removed (g\it, --h`ard), then with backslashes kept as Windows separators
        # (.\*, src\..). A closing } of a PowerShell block ({git reset --hard}) is no part of a word.
        # ^ is cmd.exe's escape but a plain character in bash and PowerShell (HEAD^): a reading
        # that keeps it too.
        backslash = any("\\" in w for w in words[k + 1:])
        caret = any("^" in w for w in words[k + 1:])
        before, readings = _branch[0], []
        for escapes in [ESCAPES] + [WINDOWS_ESCAPES] * backslash + [CARET_KEPT] * caret:
            _branch[0] = before                     # each reading starts where the line was
            args = [a if "{" in a else a.rstrip("}") for a in (escapes.sub("", w) for w in words[k + 1:])]
            # git -C's folder keeps its \ (git -C ..\other); _folder checks bash's reading of it.
            # Only git's own -C: a subcommand's (switch -C de\velop) is read like any word.
            for j in _folder_options(args) if progs[k] == "git" else ():
                args[j] = WINDOWS_ESCAPES.sub("", words[k + 1 + j])
            what = _git(args, depth) if progs[k] == "git" else _gh(args)
            if what:
                return what
            readings.append(_branch[0])
        # switch de\velop: bash reads develop, PowerShell de\velop. Develop (or unknown) wins.
        _branch[0] = next((b for b in readings if b in MAIN_BRANCHES or b == UNKNOWN), readings[-1])
    if progs[first] not in ("git", "gh"):
        shell = _shell_at(words, progs, first)
        for w in words[shell + 1:] if shell is not None else ():
            if re.search(r"\s", w):                 # bash -c "git push --force"
                what = _nested(w, depth)
                if what:
                    return what
    return None


MAX_DEPTH = 3            # commands inside commands (bash -c, $(...), submodule foreach)
TOO_DEEP = "a command nested too deeply to check (blocked to be safe)"
BUDGET = 200_000         # characters parsed per check, all passes; past it, block, not time out
GH_WORD = re.compile(r"\bgh(?:\.(?:exe|cmd|bat))?\b", re.I)
API_WORD = re.compile(r"\bapi\b", re.I)
GRAPHQL_WORD = re.compile(r"\bgraphql\b", re.I)
MUTATION = re.compile(r"\bmutation\b", re.I)
GRAPHQL_FROM = re.compile(r"query=[\"']?\s*(?:`|\$\(|@)", re.I)    # a query from a command or file
_work = [0]


def _graphql(command: str) -> bool:
    """gh, then api, then graphql: three plain searches, so linear, across lines too."""
    gh = GH_WORD.search(command)
    api = gh and API_WORD.search(command, gh.end())
    return bool(api and GRAPHQL_WORD.search(command, api.end()))


def _substitutions(text: str):
    """The commands inside $(...) and `...` that a shell would run: not inside single quotes,
    where neither bash nor PowerShell runs them. $( ) nest. A quote that never closes is plain
    text (an apostrophe in a heredoc: Don't). Linear: each find stops at the next quote."""
    i, n, quote = 0, len(text), None
    while i < n:
        c = text[i]
        if quote == "'":
            if c == "'":
                quote = None
        elif c == "'" and quote is None and text.find("'", i + 1) >= 0:
            quote = "'"
        elif c == '"':
            quote = None if quote == '"' else '"'
        elif text.startswith("$(", i):
            level, j, inner = 1, i + 2, None
            while j < n and level:
                d = text[j]
                if inner:                       # a quoted ( or ) does not count
                    inner = None if d == inner else inner
                elif d in "'\"" and text.find(d, j + 1) >= 0:
                    inner = d
                else:
                    level += {"(": 1, ")": -1}.get(d, 0)
                j += 1
            yield text[i + 2:j - 1]
            i = j
            continue
        elif c == "`":
            j = text.find("`", i + 1)
            if j >= 0:
                yield text[i + 1:j]
                i = j + 1
                continue
        i += 1


def _nested(command: str, depth: int):
    """git_danger for a command inside another ($(...), bash -c, submodule foreach). It may run
    before or after the rest of the line, and its switch changes the branch on disk: a switch
    onto develop or master (or one that cannot be known) counts for the rest of the line, a
    switch away from them does not."""
    if depth >= MAX_DEPTH:
        return TOO_DEEP
    saved = _branch[0]
    try:
        return git_danger(command, depth + 1)
    finally:
        _leave(saved)


def _leave(branch) -> None:
    """Back from a subshell or a nested command (no cd in one is followed, so the folder is the
    same): a switch onto develop or master (or one that cannot be known) counts for the rest of
    the line; a switch away from them does not."""
    if _branch[0] not in MAIN_BRANCHES and _branch[0] != UNKNOWN:
        _branch[0] = branch


def _separator(words) -> bool:
    return len(words) == 1 and set(words[0]) <= set(";&|()")


def git_danger(command: str, depth: int = 0, top: bool = True):
    """What is dangerous about a git or gh command in the command line, or None.

    Folders: the line follows one cd, when it is the line's first command, outside any subshell
    or nested command, to a folder _follow can be sure of, and joined to the rest by && (or by
    ; or a new line when the folder has no backslash, which bash would read differently and
    fail on). Any other cd, pushd, popd or Set-Location makes the folder unknown (_lost), so a
    commit or push after it counts as on develop.

    A switch off develop counts only when it surely ran before what follows: not when || | &
    follow it, nor when it was behind && || or a keyword (if ...; then git switch ...) and ;
    follows. top=False: a heredoc's text, part of the same check (one length budget)."""
    if depth == 0 and top:
        _work[0] = 0
    if _work[0] + len(command) > BUDGET:            # before any splitting: a hook must stay fast
        return TOO_LONG
    # A GraphQL query written over several lines is not one word: look at the whole text.
    if _graphql(command) and (MUTATION.search(command) or GRAPHQL_FROM.search(command)):
        return "a gh api call that changes GitHub (only lookups are allowed)"
    # $(...) runs where the line is when its command runs: after a cd, a folder not followed.
    substitutions = list(_substitutions(command))
    lost = _lost[0]
    if substitutions:
        _lost[0] = lost or any(_move(words) for join, quotes in _readings(command)
                               for words in _commands(command, join, quotes))
    try:
        for inner in substitutions:
            what = _nested(inner, depth)
            if what:
                return what
    finally:
        _lost[0] = lost
    # Every way a shell may read the line (_readings): blocked if any of them is.
    start = _branch[0], _cwd[0], _looked_up[0], _lost[0], _switched[0]
    for join, quotes in _readings(command):
        _work[0] += len(command)
        if _work[0] > BUDGET:
            return "a command too long or complex to check (blocked to be safe)"
        # Each way of reading the line starts on one branch, in one folder.
        _branch[0], _cwd[0], _looked_up[0], _lost[0], _switched[0] = start
        subshells, seen, joins = [], False, None    # joins: what may follow a followed cd
        after, switched_off = ";", None             # the separator before; (branch, behind a condition)
        for words in _commands(command, join, quotes):
            separator = _separator(words)
            if joins is not None:
                if not (separator and words[0] in joins):
                    _lost[0] = True                 # cd x || ..., cd x | ..., cd x & ...
                joins = None
            if switched_off is not None:
                was, conditional = switched_off
                follows = words[0] if separator else ";"
                if follows in ("||", "|", "&") or (conditional and follows == ";"):
                    _branch[0] = was                # the switch may not have run
                switched_off = None
            if words[0] == HEREDOC:
                what = _heredoc(words[1], depth)
                if what:
                    return what
                continue
            if separator:
                after = words[0]
                # After && || | & ( ), a later cd may not run, or runs in a subshell.
                seen = seen or words[0] != ";"
                if words[0] == "(":
                    subshells.append(_branch[0])
                elif words[0] == ")" and subshells:
                    _leave(subshells.pop())
                continue
            move = _move(words)
            if move:
                program, args, behind = move
                folder = None
                if not (seen or depth or subshells or behind or _lost[0] or _switched[0]):
                    folder = _follow(program, args)
                if folder:
                    _cwd[0], _branch[0], _looked_up[0] = folder, None, None
                    # A folder some shell reads apart (..\x, /c/x) may fail there: then only
                    # && stops the line from going on at home.
                    joins = ("&&",) if "\\" in args[-1] or args[-1].startswith("/") else ("&&", ";")
                else:
                    _lost[0] = True
                seen = True
                continue
            # A=$(false) fails, like any command; A=1 alone does not.
            if not all(ASSIGNMENT.match(w) and not re.search(r"[$`]", w) for w in words):
                seen = True
            was = _branch[0]
            what = _danger_in(words, depth)
            if what:
                return what
            if _branch[0] != was and _branch[0] not in MAIN_BRANCHES and _branch[0] != UNKNOWN:
                if after == "||":
                    _branch[0] = was                # true || git switch -c x: may never run
                else:
                    conditional = after in ("&&", "|", "&") or words[0].lower() in KEYWORDS
                    switched_off = was, conditional
            after = None
    return None


def _heredoc(text: str, depth: int):
    """git_danger for a heredoc's text (bash <<EOF runs it). A cd in it does not move the line
    it belongs to; a switch onto develop or master counts, as for a subshell."""
    saved = _branch[0], _cwd[0], _looked_up[0], _lost[0]
    try:
        return git_danger(text, depth, top=False)
    finally:
        _cwd[0], _looked_up[0], _lost[0] = saved[1], saved[2], saved[3]
        _leave(saved[0])


# NAME=value set in the command line itself (G="/c/.../gh.exe"; "$G" api ...).
# NAME=value (bash's form; not PowerShell's $NAME = value), and $NAME or ${NAME}, in one pass so
# each use gets the value set before it in the line.
VARIABLE = re.compile(
    r"(?:^|(?<=[\s;&|(]))(?P<name>[A-Za-z_]\w*)=(?:\"(?P<dq>[^\"`]*)\"|'(?P<sq>[^']*)'|(?P<bare>[^\s;&|()\"'`]*))"
    r"|\$\{(?P<use1>\w+)\}|\$(?P<use2>\w+)")
USE = re.compile(r"\$\{(\w+)\}|\$(\w+)")
TOO_LONG = "a command too long or complex to check (blocked to be safe)"


def expand_variables(command: str):
    """The command with $NAME and ${NAME} replaced by the value set before it in the same line,
    so a variable does not hide a git or gh command; values set elsewhere stay unknown. None when
    the result would pass BUDGET (many uses of a long value): too big to check in time."""
    values, out, at, size = {}, [], 0, 0
    for m in VARIABLE.finditer(command):
        if m["name"]:
            value = next(v for v in (m["dq"], m["sq"], m["bare"]) if v is not None)
            if m["sq"] is None:                 # G=$F, G="$F x": F's value, as the shell would
                value = USE.sub(lambda u: values.get(u[1] or u[2], u[0]), value)
                size += len(value)              # copies of a long value count too
                if size > BUDGET:
                    return None
            values[m["name"]] = value
            continue
        value = values.get(m["use1"] or m["use2"])
        if value is None:
            continue
        out.append(command[at:m.start()])
        out.append(value)
        size += m.start() - at + len(value)
        at = m.end()
        if size > BUDGET:
            return None
    out.append(command[at:])
    return "".join(out)


def reason_for(command: str):
    """Why the command is blocked, or None."""
    expanded = expand_variables(command)
    if expanded is None:
        return GIT_REASON.format(what=TOO_LONG)
    # One time limit and one git lookup for the whole line, both readings of it.
    _deadline[0], _looked_up[0], what = time.monotonic() + LOOKUP_SECONDS, None, None
    home = _cwd[0]
    try:
        for text in (command, expanded) if expanded != command else (command,):
            if _cwd[0] != home:             # the reading before moved (cd): start at home again
                _cwd[0], _looked_up[0] = home, None
            _branch[0], _lost[0], _switched[0] = None, False, False
            what = git_danger(text)
            if what:
                break
    finally:
        _deadline[0], _cwd[0] = 0.0, home
    if what == MAIN_WORK:
        return (f"Blocked by scripts/agent_guard.py: {MAIN_WORK}. The guard checks the branch of the "
                "folder the command runs in: yours, or the one named by git -C <folder>, or by a "
                "cd <folder> && at the start of the line. Any other change of folder (a second cd, "
                "popd, a variable, a cd in a subshell or after a switch) counts as develop: split "
                "the line, or use git -C. See CLAUDE.md, \"Git\".")
    return GIT_REASON.format(what=what) if what else None


def commands_of(event: dict, agy: bool) -> list:
    """The command line(s) to check. agy may send a JSON-encoded string: then the decoded one
    (as agent_check.py does), since the encoded form reads quoted text as bare words."""
    if agy:
        command = event["toolCall"]["args"]["CommandLine"]
        if isinstance(command, str) and command.startswith('"'):
            try:
                decoded = json.loads(command)
            except ValueError:
                decoded = None
            if isinstance(decoded, str):
                return [decoded]
        return [command]
    tool_input = event["tool_input"]
    if "command" not in tool_input and "ws" in tool_input:
        return []                       # Monitor on a WebSocket runs no shell
    return [tool_input["command"]]


def main(argv: list[str]) -> int:
    agy = "--agy" in argv
    try:
        reason = None
        event = json.load(sys.stdin)
        # Claude Code: cwd. agy: the command's own Cwd when it gives one, else the event's cwd,
        # else the workspace (workspacePaths in agy's hook docs; workspaceRoots seen before).
        args = (event.get("toolCall") or {}).get("args") or {}
        root = (event.get("workspacePaths") or event.get("workspaceRoots") or [None])[0]
        given = args.get("Cwd")
        if isinstance(given, str) and given.startswith('"'):
            try:
                given = json.loads(given)       # JSON-encoded, like CommandLine can be
            except ValueError:
                pass
        cwd = (given or event.get("cwd") or root) if agy else event.get("cwd")
        if isinstance(cwd, str) and isinstance(root, str) and not os.path.isabs(cwd):
            cwd = os.path.join(root, cwd)           # a Cwd relative to the workspace
        _cwd[0] = cwd if isinstance(cwd, str) and os.path.isdir(cwd) else None
        _from_hook[0] = True
        for command in commands_of(event, agy):
            reason = NOT_TEXT if not isinstance(command, str) else reason_for(command)
            if reason:
                break
        deny = reason is not None
    except Exception as e:  # unreadable input: block, since agy would otherwise allow it
        deny, reason = True, f"scripts/agent_guard.py could not read the tool call ({e}); blocked to be safe."
    finally:
        _from_hook[0] = False
    if agy:
        # No objection is no output at all. "allow" would approve the command and override the
        # session's own permission rules, and agy reads {} as a deny.
        if deny:
            print(json.dumps({"decision": "deny", "reason": reason}))
        return 0
    if deny:
        print(reason, file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
