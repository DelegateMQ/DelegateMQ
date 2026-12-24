---
name: dmq-review
description: How DelegateMQ code reviews run with two AI agents (Claude Code and Antigravity/agy reviewing each other's work), and how to double-check a proposal or plan. Use when asked to review a change, a commit or a branch, to get a second opinion, to triage review findings, or to check a plan before the work; it picks the reviewer, the scope, the model and the report format.
---

# Code review with two AI agents

Claude Code and Antigravity (`agy`) review each other's work: either can run the other headless
as a read-only second reviewer. Both use the same checklist, `.claude/agents/dmq-reviewer.md`
(the rules in `CLAUDE.md` and the skills, then ordinary bugs).

| From | Use | Runs |
|---|---|---|
| Claude Code | the `dmq-reviewer` agent | a Claude subagent |
| Claude Code | skill `agy-review` (or the `agy-reviewer` agent) | `agy -p` with Gemini |
| agy | skill `claude-review` | `claude -p --agent dmq-reviewer` |

"Review" means read and report. Fix nothing, and build or run nothing beyond
`scripts/check_rules.py`, unless the person asks. The same skills also double-check a
**proposal or plan** before work starts (section 6). When the other agent is out of quota, the
calling agent's own reviewer does the cross-check, and the report says so (section 7).

**When.** A pull request into `develop` whose change is critical (section 5: `python
scripts/review_model.py <base>...<id>` prints `critical`) gets a review by the other agent
before it merges, and the person decides on its findings. For other changes the cross-check is
optional: ask for it when a second opinion is worth the time. The release PR into `master`
carries only what `develop` already had reviewed, and Dependabot's PRs are checked by CI.

## 1. Snapshot and scope

A review takes from seconds (Claude) to several minutes (agy). Files edited meanwhile would give
the reviewer a mix of old and new, so the caller freezes the tree first:

```
python scripts/review_snapshot.py --range     # prints <base>...<id>
```

`<id>` is a commit holding committed, staged, unstaged and untracked files (not gitignored ones),
with `HEAD` as its parent. It is built in a temporary index: the real index, the files and the
branches do not change, and no branch points to it. The reviewer reads only that commit:

```
git diff <base>...<id>       # the whole change
git show <id>:<path>         # a file as it was
```

**Scope.** `<base>` is the branch's upstream (`origin/feature/<issue>-<name>` on an issue branch),
so the default scope is what has not been pushed yet: unpushed commits plus the working tree.
Work here is pushed often, so when the person asks about something else, set the range
yourself, with commit ids (agy denies `@{...}`):

- "review the last commit": `<HEAD~1 id>...<id>` (with a clean tree, `HEAD~1...HEAD`);
- "review the branch" or "since the release": `master...<id>`, or the release tag;
- a file list narrows the review in the prompt, not the range.

If the range is empty, say so and ask what to review. Line numbers in the findings refer to the
snapshot; the caller checks them with `git show <id>:<path>` too.

## 2. Read-only, enforced

Instructions alone are not enough, so each path is enforced:

- **agy** runs with `.claude/skills/agy-review/review-settings.json`: default mode (headless
  `auto` would approve edits), file writes and MCP tools denied, only read-only git commands
  allowed, and a character allow-list with no quotes, so no command can be nested in an allowed
  one or hide an option.
- **`claude -p`** from agy runs in `dontAsk` mode with no Edit or Write tool, an allow-list of
  read-only git commands and the agent's guard hook; a proposal check gets no shell at all.
- **Claude subagents** inherit the parent's permission mode, which may skip every check, so
  `dmq-reviewer` and `agy-reviewer` carry a PreToolUse hook, `scripts/review_bash_guard.py`,
  that lets only exact read-only commands through (read-only git, `check_rules.py` without
  `--write-baseline`, the two review scripts, and for `agy-reviewer` the quota check and the agy
  command), checking each argument as the
  shell will pass it, and refuses any path outside the repository. It blocks on any failure of
  its own. `python scripts/test_agent_scripts.py` tests it, and the agy settings.
- **Read-only, nearly:** `git status` refreshes the index under `index.lock`, so a review running
  while you commit can make the commit fail with "index.lock exists". Retry the commit.

## 3. Triage: the review is a second opinion

A reviewer is often right and sometimes wrong: it misreads a template, assumes a desktop
platform, flags a risk the design already accepts, or proposes a fix worse than the problem.
Don't apply findings as they come. For each one:

1. **Check it against the code**, in the snapshot. Read the lines; when it is cheap, prove it
   (`check_rules.py`, a grep for the other ports, a small desktop build if the person allows).
   "The reviewer said so" is not evidence.
2. **Give a verdict:** **valid** (real, fix as suggested), **valid, other fix** (real, but fix it
   differently: say how and why), **invalid** (quote the line, test or doc that shows it), or
   **decision** (real or possible, but the answer is a choice).
3. **Re-grade** severity when the evidence says so, and say so.

A finding is a **decision** for the person, not for the agent, when it touches a public API or
default, a `DMQ_*` macro's meaning, an error-reporting policy, a supported platform or port, a
trade-off with no clear winner (code size against features, strictness against convenience),
public wording, or a disagreement between the two agents that the evidence does not settle.

Then report the triage (section 4), ask each decision (Claude Code: the AskUserQuestion tool,
two or three options, recommendation first), and fix nothing until the person says so: when
asked to "review and fix", fix the valid ones and still wait on the decisions. Challenge an
invalid blocker by resuming the reviewer (`agy -r`, `claude --resume`) with the evidence. After
fixes, take a new snapshot and ask the same session to re-check (`git diff <old id> <new id>`).

## 4. Triage report format

| Marker | Verdict | Meaning |
|---|---|---|
| 🟢 | valid | real problem, fix as suggested |
| 🟡 | other fix | real, but narrower than claimed or the fix needs changing |
| 🔴 | invalid | not a problem; the evidence says why |
| 🔵 | decision | the person chooses |

The word stays next to the marker, so the report reads without colour.

- A count line first: the range, number of findings, count per marker.
- One table row per finding: number, marker with verdict and severity, the reviewer's claim in a
  few words, the evidence, the action. A re-graded severity shows the old one struck through.
- After the table, each decision with two or three numbered options, recommendation first.
- Last, a "Next" line: what will be fixed once the person agrees, and what is closed.

Example (made up):

> ### agy review: triage
>
> Range `3f1a9c2...a1b2c3d` · 4 findings · 🟢 1 · 🟡 1 · 🔴 1 · 🔵 1
>
> | # | | Reviewer's claim | Evidence | Action |
> |---|---|---|---|---|
> | 1 | 🟢 valid · blocker | `Timer.cpp:88` logs under the timer lock | `DMQ_LOG_WARN` inside `LockGuard`; the spy log sink takes that lock | Log after the lock is released |
> | 2 | 🟡 other fix · bug | `xqueue.h:40` capacity should be 64 | It must be tunable, not just larger | New `DMQ_QUEUE_CAPACITY`, default unchanged |
> | 3 | 🔴 invalid · ~~blocker~~ | `Thread.cpp:120` frees its own stack | Freed by the joining thread (`Thread.cpp:141`) | None; agy agreed when shown |
> | 4 | 🔵 decision · bug | A full queue drops the message silently | It reports through `DelegateError`; faulting is the other option | Asking ↓ |
>
> **Decision (4):** on a full queue...
> 1. Fault, as the rules default to (recommended).
> 2. Report and drop, as now, documented.
>
> **Next:** fix 1 and 2 once you agree; 3 is closed.

### Two reviewers, one report

When both reviewers check the same snapshot (`dmq-reviewer` and agy, most often from Claude
Code), the person gets one report, not two:

- **The heading names both reviewers and the models the runs used**, filled in at report time
  (the skills keep saying "the critical model", never a name).
- **A line on how each run went**, before the count line: time, quota (agy only: Claude has no
  usage command, section 7), nothing denied; or the quota notice of section 7 when one reviewer
  stood in for the other.
- **Duplicates merged**, with the count shown: "N findings, M once duplicates are merged". A
  claim both raised is one row.
- **Each claim says who raised it:** `(both)`, `(agy)` or `(Claude)`. A claim both raised is
  stronger evidence; one the two disagree on, that the evidence doesn't settle, is a decision
  (section 3).
- **One line on what both checked and found fine**, after the table, so the person sees what was
  checked and not only what was wrong.

Example (made up):

> ### Claude (<claude critical model>) + agy (<agy critical model>) review: triage
>
> Claude: 3 min, nothing denied. agy: 9 min, quota ok (5h 71%), nothing denied.
>
> Range `develop...e4f5a6b` · 5 findings, 4 once duplicates are merged · 🟢 2 · 🔴 1 · 🔵 1
>
> | # | | Reviewer's claim | Evidence | Action |
> |---|---|---|---|---|
> | 1 | 🟢 valid · bug (both) | `ThreadZephyr.cpp:210` reads the queue after `k_thread_abort` | The control block is gone by then | Read it before the abort |
> | 2 | 🟢 valid · nit (agy) | `PORTING.md` still names the old macro | Renamed in this change | Update the doc |
> | 3 | 🔴 invalid · ~~bug~~ (Claude) | `Timer.cpp:95` misses a wrapped tick | Handled at `Timer.cpp:101`; the wrap test covers it | None |
> | 4 | 🔵 decision · bug (agy) | A full ISR ring drops the newest message | Report and drop, or fault: a policy choice | Asking ↓ |
>
> Both checked and found fine: no heap use added to library code, and every new `.cpp` self-guards.
>
> **Decision (4):** on a full ISR ring...
> 1. Fault, as the rules default to (recommended).
> 2. Report and drop, documented.
>
> **Next:** fix 1 and 2 once you agree; 3 is closed.

## 5. Models

Each side reviews with the other vendor's model, so the two do not share the same blind spots.

Models are named by **role**, and the names live in one file, `scripts/review_models.json`:
`usual` and `critical` for each vendor, and `runner` for the Claude agent that only runs agy.
`python scripts/review_model.py <base>...<id>` prints the role and its models, for example
`critical: claude=<model> agy=<model>` and a `files:` line, or `usual: claude=<model> agy=<model>`.
`python scripts/review_model.py --role <role>` prints one role's line without looking at git:
the critical model for a usual change (a deeper review, the quota fallback) or for a plan.
Skills and docs say "the critical model", never a name; a test fails when a name appears
outside the table.

| Reviewer | Model | Set in |
|---|---|---|
| `dmq-reviewer` (Claude subagent) | `claude` usual, or critical | agent header (usual); the caller passes the critical one, and a hook makes sure of it |
| `claude-review` (agy runs `claude -p`) | `claude` usual, or critical | `--model` in the command |
| `agy-review` (Claude runs `agy -p`) | `agy` usual, or critical | `--model` in the command |
| `agy-reviewer` (Claude subagent) | `claude` runner | agent header: it only runs agy and passes the reply back |

Agent headers can't read a file, so they hold the name itself; a test checks that each matches
the table. Claude names are Claude Code tier aliases, which follow new versions; agy names are
exact ids that go stale. When agy rejects a name, or `python scripts/review_model.py --check-agy`
prints `stale`, change the table (and nothing else).

**Critical** means the change touches code where a missed bug compiles on the desktop and
faults, deadlocks or corrupts memory on an MCU (`port/os/`, `port/fault/`, the allocators,
timers, ISR helpers, `DelegateOpt.h`, `DelegateSelect.h`, the config headers, the atomics and
locks in `delegate/`), or the review tooling and hooks. The list lives in one place, `CRITICAL`
in `scripts/review_model.py`; to decide, run `python scripts/review_model.py <base>...<id>`.

In Claude Code a hook (`scripts/review_model.py --hook`) stops a `dmq-reviewer` subagent that
would start on a smaller model when the change it will review is critical: the range named in
its prompt, or with none, the change since the upstream. Start it again
with the critical model its message names. When the person named another model, keep it and
write `model: the person's choice` in the prompt. A model named in the request always wins.

## 6. Proposals: double-check a plan before the work

Before larger work (a new port, a change to the dispatch path, a public API), one agent's plan
can be checked by the other: "have agy double-check this proposal" in Claude Code, or "have
Claude double-check it" in agy.

1. **The caller writes the proposal** to `.reviews/<topic>-proposal.md` (gitignored). The other
   agent does not see the conversation, so it stands alone: goal, numbered points, why, options
   already rejected, what to check. agy can read only inside the repository: copy any outside
   file it needs into `.reviews/` first.
2. **The other agent checks it against the repository**, read-only, with the same safeguards as
   a code review: for each point agree, disagree or partly, with evidence and confidence; then
   what is missing or risky; judgment calls as decisions; a verdict (go, go with changes,
   rethink). It does not rewrite the plan.
3. **The caller saves the reply** to `.reviews/<topic>-agy.md` or `-claude.md` and triages it as
   in section 3, in the format of section 4.
4. **The caller writes `.reviews/<topic>-resolved.md`**: the final plan and what happened to each
   point. Work continues from it once the person agrees. A resolved plan worth keeping goes
   into the right doc or skill.

## 7. When the other agent is out of quota

The review still happens: the calling agent's own reviewer does it, and the report says so.
Never fall back silently, and fix nothing before the person answers (section 3).

**Detecting it.**

- **Claude Code → agy:** before the run, `python scripts/review_quota.py <model>`, with
  `--critical` when `review_model.py` prints `critical`. It reads `agy usage --json` and prints
  `ok ...`, `low <group>: <window> <pct> (resets <time>)` or `unknown: <reason>`. `low` (under
  10% of the 5-hour or the weekly limit, 20% for a critical change) means fall back; `unknown`
  means run agy anyway. A run that fails with a quota or rate-limit error also means fall back.
  The `agy-reviewer` agent does both checks itself and returns `QUOTA: ...` instead of findings:
  it can't start another agent, so the parent session falls back.
- **agy → Claude Code:** Claude Code has no usage command outside an interactive session
  (`/usage`), so `claude-review` finds out by trying: `is_error: true` with a usage-limit or
  rate-limit message in `result` means fall back.
- Any other failure is "the review did not finish", never "no findings", and not a reason to
  fall back. The error texts aren't known yet: the first time one is seen, copy it into the
  skill (`agy-review` section 3, `claude-review` section 3) so the match can be exact.

**The fallback.**

- **In Claude Code:** the `dmq-reviewer` agent on the critical model (`python scripts/review_model.py --role critical`,
  even when the change is usual), same range,
  same prompt. If `dmq-reviewer` already reviewed that range in this review (the two often run
  together), don't run it again: the cross-check is skipped.
- **In agy:** run the headless review command of skill `agy-review` section 2 (same range,
  same prompt, the critical model when `review_model.py` says so). Claude ran out, not Gemini,
  so it has quota; `--sandbox` and `review-settings.json` keep it read-only, and a fresh session
  doesn't see the author's conversation. Don't review in the authoring session itself: nothing
  enforces read-only there.
- Triage and report as sections 3 and 4.

**The notice** is the report's first line, before the count line: which reviewer and model ran,
why, and when the quota resets, so the person can ask for the cross-check again then. When the
reset time isn't known (a quota error during the run, or Claude Code's limit), say so: "reset
time unknown; `agy usage` shows it" for agy, "`/usage` shows it" for Claude Code.

> agy has 4% of its 5-hour quota left (resets 18:16Z): reviewed by Claude (<model>) instead. Same
> model family as the author, so a less independent check.

> agy has 4% of its 5-hour quota left (resets 18:16Z): cross-check skipped, `dmq-reviewer`
> already reviewed this range.

> Claude Code hit its usage limit (reset time unknown; `/usage` shows it): reviewed by agy
> (<model>) instead, in a separate sandboxed session. Same model as the author, so a less
> independent check.

To check quota by hand: `agy usage` in a terminal; `/usage` in an interactive Claude Code session.
