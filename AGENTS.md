# Agent instructions

The rules for working in this repository are in [CLAUDE.md](CLAUDE.md). Read it before changing anything, and follow it as if it were this file. It applies to every coding agent, not only Claude Code.

Skills with detailed rules for specific areas live in `.agents/skills/` (mirrored from `.claude/skills/` by `scripts/sync_agent_skills.py`). Load the matching skill before working in its area. `CLAUDE.md` lists the library rules in one line each; the full rules are in `.agents/skills/dmq-library/SKILL.md` (any change under `src/delegate-mq/`): an agent that can't load skills reads that file directly. Edit skills under `.claude/skills/`, never under `.agents/skills/`, then run the script.
