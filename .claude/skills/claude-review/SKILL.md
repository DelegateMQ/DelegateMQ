---
name: claude-review
description: Delegate a read-only DelegateMQ code review, or a double-check of a proposal or plan, to Claude Code (the claude CLI) and return its findings to agy. Use from Antigravity (agy) when the user asks for a Claude second opinion on code or on a proposal. Needs Claude Code installed and signed in.
---

# Claude code review (from agy)

Delegate an independent, read-only code review to `claude` (Claude Code CLI) and report the
findings back in this session. For a proposal or plan instead of code, use section 5.

> Use this skill from **agy** only. Inside Claude Code, use the `dmq-reviewer` agent or
> `agy-review` instead.

The process (scope, triage, models, report format) is in skill `dmq-review`: read it first.

## 1. Snapshot and scope

- **Freeze the tree:** `python scripts/review_snapshot.py --range` prints `<base>...<id>`: the
  unpushed commits plus the working tree, frozen in commit `<id>` without touching the index or
  the files. Set another range when the person asks (`dmq-review` section 1).
- `--agent dmq-reviewer` makes Claude load `.claude/agents/dmq-reviewer.md`, the checklist.

## 2. Run `claude` headlessly

From the repository root, with stdin closed (avoids a 3-second stdin wait).

**Windows PowerShell:**

```powershell
$null | claude `
  --agent dmq-reviewer `
  -p "Review the range <base>...<id>: git diff <base>...<id>, and git show <id>:<path> for changed files." `
  --model <model> `
  --permission-mode dontAsk `
  --tools "Read,Grep,Glob,Bash" `
  --allowedTools "Read,Grep,Glob,Bash(git status),Bash(git status *),Bash(git diff *),Bash(git log),Bash(git log *),Bash(git show *),Bash(git branch --show-current),Bash(git branch --list),Bash(git rev-parse *),Bash(git ls-files),Bash(git ls-files *),Bash(python scripts/check_rules.py),Bash(python scripts/check_rules.py *),Bash(python3 scripts/check_rules.py),Bash(python3 scripts/check_rules.py *)" `
  --disallowedTools "Bash(*--output*),Bash(*--ext*),Bash(*--no-index*),Bash(*--write-baseline*),Bash(*../*),Bash(* /*),Bash(* ~*)" `
  --output-format json
```

**Linux and macOS:**

```bash
claude \
  --agent dmq-reviewer \
  -p "Review the range <base>...<id>: git diff <base>...<id>, and git show <id>:<path> for changed files." \
  --model <model> \
  --permission-mode dontAsk \
  --tools "Read,Grep,Glob,Bash" \
  --allowedTools "Read,Grep,Glob,Bash(git status),Bash(git status *),Bash(git diff *),Bash(git log),Bash(git log *),Bash(git show *),Bash(git branch --show-current),Bash(git branch --list),Bash(git rev-parse *),Bash(git ls-files),Bash(git ls-files *),Bash(python scripts/check_rules.py),Bash(python scripts/check_rules.py *),Bash(python3 scripts/check_rules.py),Bash(python3 scripts/check_rules.py *)" \
  --disallowedTools "Bash(*--output*),Bash(*--ext*),Bash(*--no-index*),Bash(*--write-baseline*),Bash(*../*),Bash(* /*),Bash(* ~*)" \
  --output-format json < /dev/null
```

Replace `<model>` (below), `<base>` and `<id>` (commit ids) everywhere.

- **Read-only:** `--tools` removes Edit and Write entirely; `dontAsk` with `--allowedTools`
  permits only read-only git and `check_rules.py`, and denies anything else without asking.
  Every pattern has a space before `*`: `Bash(git diff*)` would also match
  `git difftool -x <command>`, which runs any program. The `dmq-reviewer` agent's own hook
  (`scripts/review_bash_guard.py`) applies too (tested 2026-12-11: `claude --agent dmq-reviewer
  -p` blocked `git status @x`), and it also blocks what the patterns can't see: quoted options
  and paths outside the repository (`git diff` with such a path reads it without `--no-index`).
- **Model:** the `claude=` name that `python scripts/review_model.py <base>...<id>` prints
  (`dmq-review` section 5). When the person asks for a deeper review of a usual change, take
  the critical one from `python scripts/review_model.py --role critical`. A model the person names wins.

## 3. Parse the JSON result

```json
{ "type": "result", "subtype": "success", "is_error": false, "session_id": "...",
  "result": "...", "permission_denials": [], "duration_ms": 1512 }
```

- Check `is_error == false` and `subtype == "success"`.
- Take `result` (the review) and `session_id` (for follow-ups).
- If `permission_denials` is not empty, a command was refused: note it, or run again with a
  narrower prompt.
- **A usage limit:** `is_error: true` (or a non-zero exit) with a usage-limit or rate-limit
  message. Claude Code has no usage command outside an interactive session, so this is how you
  find out. Don't retry; run agy's own headless review of the range instead and put the notice
  first, as `dmq-review` section 7 says. The exact message isn't known yet: the first time you see it, copy it here.
  Any other failure is "the review did not finish", never "no findings".

Follow-up: the same command with `--resume "<session_id>"` and a new prompt ("I fixed findings 1
and 3: review the new snapshot <new id> ..." or "Finding 2 says X, but <file:line> shows Y. Do you
agree?").

## 4. Triage, then report

Claude is a second opinion, not the truth. Triage each finding against the snapshot and report in
the format of `dmq-review` sections 3 and 4 (🟢 valid, 🟡 other fix, 🔴 invalid, 🔵 decision).
Ask each decision in the chat, two or three options, recommendation first. Fix nothing until the
person says so.

## 5. Proposal mode: double-check a plan

As `dmq-review` section 6: write `.reviews/<topic>-proposal.md`, run the command of section 2
with these changes, save the reply to `.reviews/<topic>-claude.md`, triage, then write
`.reviews/<topic>-resolved.md`.

- The critical `claude=` model (`python scripts/review_model.py --role critical`): a plan has no range, and it comes before
  larger work.
- No `--agent` (the reviewer checklist is for code), so no guard hook either: give it no shell
  at all, `--tools "Read,Grep,Glob"` and `--allowedTools "Read,Grep,Glob"`, and drop
  `--disallowedTools`. A proposal check reads files; it doesn't need git.
- This prompt:

```
Read .reviews/<topic>-proposal.md, CLAUDE.md and AGENTS.md. Double-check the proposal against this repository: read the docs and code it relies on and verify its claims. For each numbered point say agree, disagree or partly, with evidence (file:line) and confidence. Then list what is missing or risky, mark judgment calls as decisions with two or three options, and end with a verdict: go, go with changes, or rethink. Do not rewrite the plan.
```
