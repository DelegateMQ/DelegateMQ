# Agent instructions

The rules for working in this repository are in [CLAUDE.md](CLAUDE.md). Read it before changing anything, and follow it as if it were this file. It applies to every coding agent, not only Claude Code.

Skills with detailed rules for specific areas live in `.agents/skills/` (mirrored from `.claude/skills/` by `scripts/sync_agent_skills.py`). Load the matching skill before working in its area. Edit skills under `.claude/skills/`, never under `.agents/skills/`, then run the script.
