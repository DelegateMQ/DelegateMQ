---
name: agy-review
description: Delegate a read-only DelegateMQ code review, or a double-check of a proposal or plan, to the Antigravity CLI (agy, Gemini) and return its findings to Claude. Use from Claude Code when the user asks for an agy or Gemini second opinion on code or on a proposal. Needs agy installed and signed in.
---

# agy code review

Delegate an independent, read-only code review to `agy` (Antigravity CLI) and report the
findings back in this session. For a proposal or plan instead of code, use section 6.

> Use this skill from **Claude Code** only. Inside agy, use `claude-review` instead; agy uses
> only this skill's section 2 command, as its fallback when Claude Code is out of quota
> (`dmq-review` section 7).

The process (scope, triage, models, report format) is in skill `dmq-review`: read it first.

## 1. Snapshot and scope

- **Freeze the tree:** `python scripts/review_snapshot.py --range` prints `<base>...<id>`: the
  unpushed commits plus the working tree (staged, unstaged, untracked), frozen in commit `<id>`
  without touching the index or the files. agy reviews `<id>`, so edits made during the review
  don't change what it sees. Set another range when the person asks (`dmq-review` section 1).
- The snapshot holds every untracked file that is not gitignored, leftovers included: tell the
  person which ones it picked up (`git status --short`). Everything agy reads goes to Gemini;
  the repository is public, but a stray local file (credentials, a board capture) may not be.
- The checklist is `.claude/agents/dmq-reviewer.md`, plus `CLAUDE.md` and the skills it names
  for the areas the diff touches.
- **Quota:** pick the model (section 2), then `python scripts/review_quota.py <model>`, with
  `--critical` for a critical change. `ok` or `unknown`: run agy. `low ...`: don't run agy;
  fall back to `dmq-reviewer` on the critical model (`python scripts/review_model.py --role critical` names it, even for
  a usual change), with the notice (`dmq-review` section 7).
  With the `agy-reviewer` agent, the agent runs this check and returns `QUOTA: ...` instead of
  findings; the session that started it falls back.

## 2. Run `agy` headlessly

From the repository root, on **one line** (the agent hook matches it exactly):

```bash
agy --model <model> --sandbox --settings ".claude/skills/agy-review/review-settings.json" --output-format json --print-timeout 10m -p "Read .claude/agents/dmq-reviewer.md and CLAUDE.md and review as they say. Review the range <base>...<id>: the change is git diff <base>...<id>, and read changed files with git show <id>:<path>, not from the working tree. Do not run review_snapshot.py. The only commands you may run are git status, git diff, git log, git show, git rev-parse, git ls-files, git branch --show-current and python scripts/check_rules.py with optional src/delegate-mq/ file arguments: anything else ends the review. Use no quotes, pipes or redirection in commands. Use your file tools to read anything else."
```

Replace `<model>` (below), `<base>` and `<id>` (both commit ids) everywhere.

- **Do not pass `--mode plan`**: headless, it writes a plan file and stops waiting for approval.
- **Pass the prompt with `-p "..."`**, not over stdin. No `"`, `$`, backtick or backslash inside it.
- **Model:** the `agy=` name that `python scripts/review_model.py <base>...<id>` prints, for
  the `usual` or `critical` role (`dmq-review` section 5). A model the person names wins. The
  critical model can take over 10 minutes on a large change: run it in the background with
  `--print-timeout 25m`.

### How read-only is enforced

`review-settings.json` (from the OBDMind repository, where it was tested on 2026-12-10, agy on
Windows; here with `check_rules.py`, anchors and the outside-path rules, tested 2026-12-11):

- `"agentMode": ""` keeps the default mode. Without it `agy -p` runs in `auto` mode, which
  approves workspace edits.
- `deny` blocks `write_file(*)` (agy's edit tool too), `mcp(*)` (agy has the user's MCP
  servers), any command with a character outside letters, digits, space and `._/:=~+,-`, and
  `--output`, `--ext` or `--no-index`. Deny beats allow. The character allow-list is there
  because shells have many ways to nest a command in an allowed one (`$(...)`, backticks,
  `<(...)`, `(...)`, `@(...)`, and cmd.exe's `^` and `%`); a list of bad characters missed
  some. No `*` either: before bash 5.2 the glob `.*` matches `..`, a path outside the repository. With no `^`, a range is written `<id>~1`, not `<id>^`.
- `deny` also blocks any argument that starts with `/`, `~` or a drive letter, or holds `..` as
  a path step: `git diff <path> <path>` switches to `--no-index` on its own when a path is
  outside the working tree, and would send any readable file to Gemini.
- `allow` lists the read-only git commands, and `check_rules.py` with file arguments only (never
  `--write-baseline`), as regexes anchored with `^...$`: agy on Windows matches the whole line
  anyway, and the anchors keep that true wherever it doesn't. The deny rules use `(?s)` so a
  multi-line command can't slip past `.`. `python scripts/test_agent_scripts.py` checks these
  regexes against good and bad commands. `git branch` is
  allowed only with exactly one listing option: `git branch --list --no-list -D x` would delete
  a branch.

Not verified: whether `--settings` replaces or merges a person's global agy permissions
(`~/.gemini/antigravity-cli/settings.json`). A global `allow` for a write command (a commit, a
build) could then let it through. Keep global allow rules out of the machine that runs reviews,
or check `agy` with one before relying on this.

A command that is neither allowed nor denied is soft-denied: the run ends at once with
`status: SUCCESS`, an empty `response`, and an entry in `denied_actions`. The work so far is
lost, which is why the prompt lists what may run. `agy` does not accept `$schema` in a
`--settings` file. An explicit deny (tested 2026-12-11 with `git diff --stat /dev/null
../CLAUDE.md`) refuses that one command and the run goes on; only a soft deny ends it.

## 3. Parse the JSON result

`--output-format json` prints one object:

```json
{ "conversation_id": "...", "status": "SUCCESS", "response": "...",
  "duration_seconds": 15.2, "num_turns": 1, "denied_actions": [] }
```

- `status == "SUCCESS"` with an **empty `response`** means a command was denied and the review
  did not finish: check `denied_actions`, tighten the prompt, run again.
- **A quota or rate-limit failure** (a status other than `SUCCESS`, or an error, that mentions
  quota, a limit or exhaustion): don't retry; fall back as `dmq-review` section 7 says (the
  `agy-reviewer` agent returns `QUOTA: ...` instead). The
  exact output isn't known yet: the first time you see it, copy it here. Any other failure is
  "the review did not finish", never "no findings".
- Keep `conversation_id` for follow-ups.

## 4. Follow-up

Resume the same conversation with `-r`, same flags, on one line:

```bash
agy -r "<conversation_id>" --model <model> --sandbox --settings ".claude/skills/agy-review/review-settings.json" --output-format json --print-timeout 10m -p "I fixed findings 1 and 3: review the new snapshot <new id> (git diff <old id> <new id> shows what changed) and confirm whether any blockers remain."
```

To challenge a finding: "Finding 2 says X, but <file:line> in <id> shows Y. Do you agree?"

## 5. Triage, then report

agy is a second opinion, not the truth. Triage each finding against the snapshot and report in
the format of `dmq-review` sections 3 and 4 (🟢 valid, 🟡 other fix, 🔴 invalid, 🔵 decision).
Ask each decision with the AskUserQuestion tool. Fix nothing until the person says so.

## 6. Proposal mode: double-check a plan

The process is in `dmq-review` section 6.

1. **Write the proposal** to `.reviews/<topic>-proposal.md`, standing alone.
2. **Run agy** with the command of section 2, the critical `agy=` model (`python scripts/review_model.py --role critical`: a
   plan has no range, and it comes before larger work), and this prompt:
   ```
   Read .reviews/<topic>-proposal.md, CLAUDE.md and AGENTS.md. Double-check the proposal against this repository: read the docs and code it relies on and verify its claims. For each numbered point say agree, disagree or partly, with evidence (file:line) and confidence. Then list what is missing or risky, mark judgment calls as decisions with two or three options, and end with a verdict: go, go with changes, or rethink. Do not rewrite the plan. The only commands you may run are git status, git diff, git log, git show, git rev-parse, git ls-files and git branch --show-current: anything else ends the review. Use no quotes, pipes or redirection in commands. Use your file tools to read anything else.
   ```
3. **Save the reply** to `.reviews/<topic>-agy.md` yourself: the `conversation_id`, then `response`.
4. **Triage** each point; challenge an invalid one with `agy -r` and the evidence; ask each decision.
5. **Resolve:** write `.reviews/<topic>-resolved.md`, show the person the triage and the changes
   to the plan, and continue from the resolved plan once they agree.
