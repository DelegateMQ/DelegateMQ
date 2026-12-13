"""
Tests for the AI-agent scripts: review_bash_guard.py (what a review agent may run),
review_model.py (which changes are critical), review_quota.py (agy's quota before a cross-check)
and agent_check.py (the after-edit hook).
Standard library only; CI runs it in rules.yml. See skill dmq-review.

Usage:
    python scripts/test_agent_scripts.py
"""

import json
import os
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import agent_check  # noqa: E402
import review_bash_guard as guard  # noqa: E402
import review_model  # noqa: E402
import review_quota  # noqa: E402

AGY = ('agy --model gemini-4-neon-high --sandbox --settings '
       '".claude/skills/agy-review/review-settings.json" --output-format json '
       '--print-timeout 10m -p "Review the range 3f1a...a1b2: git diff 3f1a...a1b2."')


class BashGuard(unittest.TestCase):
    def test_allows_read_only(self):
        for cmd in (
            "git status --short",
            "git diff 3f1a9c2...a1b2c3d",
            "git diff --stat master...a1b2c3d",
            "git show a1b2c3d:src/delegate-mq/extras/util/Timer.cpp",
            "git log --oneline -5",
            "git branch --show-current",
            "python scripts/check_rules.py",
            "python scripts/check_rules.py --list",
            "python3 scripts/check_rules.py src/delegate-mq/extras/util/Timer.cpp src/delegate-mq/delegate/Signal.h",
            "python scripts/review_snapshot.py",
            "python scripts/review_snapshot.py --range",
            "python scripts/review_model.py 3f1a9c2...a1b2c3d",
        ):
            self.assertTrue(guard.allowed(cmd), cmd)

    def test_blocks_writes_and_nesting(self):
        for cmd in (
            "python scripts/check_rules.py --write-baseline",
            "python scripts/check_rules.py src/delegate-mq/x.h --write-baseline",
            "python scripts/review_model.py --hook",
            "python scripts/sync_agent_skills.py",
            "git diff --output=x",
            'git diff --"output"=x',
            "git diff --ext-diff",
            "git diff --no-index a b",
            "git status > x",
            "git status | tee x",
            "git status; rm -rf src",
            "git status $(touch x)",
            "git status `touch x`",
            "git status @(New-Item x)",
            "git status (New-Item x)",
            "git branch new",
            "git branch --list --no-list -D x",
            "git checkout master",
            "git commit -m x",
            "cmake --build build",
            "rm scripts/check_rules.py",
            'git log "unbalanced',
            AGY,
        ):
            self.assertFalse(guard.allowed(cmd), cmd)

    # git diff reads any file named outside the working tree, without --no-index.
    OUTSIDE = (
        "git diff /dev/null ../secret.txt",
        "git diff /etc/passwd /dev/null",
        "git diff ~/.ssh/id_rsa README.md",
        "git diff C:/Users/x/.env README.md",
        "git diff .. README.md",
        "git diff src/.. README.md",
        "git diff --relative=/etc a...b",
        "git show a1b2c3d:../outside.txt",
        "git log HEAD^",
        "git log %PATH%",
        "git diff .*/secret.txt README.md",
        "git ls-files --exclude-from=C:secret.txt",
        "git show a1b2c3d:C:secret.txt",
    )

    def test_blocks_paths_outside_the_repository(self):
        for cmd in self.OUTSIDE:
            self.assertFalse(guard.allowed(cmd), cmd)

    def test_agy_command_only_for_agy_reviewer(self):
        self.assertTrue(guard.allowed(AGY, agy=True))
        self.assertTrue(guard.allowed('agy -r "abc-123" ' + AGY[4:], agy=True))
        self.assertFalse(guard.allowed(AGY.replace("review-settings.json", "other.json"), agy=True))
        self.assertFalse(guard.allowed(AGY[:-1] + ' $(touch x)"', agy=True))
        self.assertFalse(guard.allowed(AGY + " > out.json", agy=True))

    def test_quota_check_only_for_agy_reviewer(self):
        for cmd in ("python scripts/review_quota.py gemini-4-neon-high",
                    "python3 scripts/review_quota.py gemini-4-neon-xhigh --critical"):
            self.assertTrue(guard.allowed(cmd, agy=True), cmd)
            self.assertFalse(guard.allowed(cmd), cmd)
        for cmd in ("python scripts/review_quota.py",
                    "python scripts/review_quota.py gemini-4-neon-high --other",
                    "python scripts/review_quota.py ../x",
                    "python scripts/review_quota.py gemini; rm x",
                    "python scripts/review_quota.py gemini > x"):
            self.assertFalse(guard.allowed(cmd, agy=True), cmd)

    def test_hook_blocks_on_bad_input(self):
        for stdin in ("not json", json.dumps({"tool_input": {}}),
                      json.dumps({"tool_input": {"command": "git status > x"}})):
            p = subprocess.run([sys.executable, str(HERE / "review_bash_guard.py")], input=stdin,
                               capture_output=True, text=True)
            self.assertEqual(p.returncode, 2, stdin)
        p = subprocess.run([sys.executable, str(HERE / "review_bash_guard.py")],
                           input=json.dumps({"tool_input": {"command": "git status"}}),
                           capture_output=True, text=True)
        self.assertEqual(p.returncode, 0)


class AgySettings(unittest.TestCase):
    """The agy review settings: a command runs only if an allow regex matches and no deny regex
    does. Matched with search(), not fullmatch(), so the tests hold even where agy doesn't
    match whole lines: the ^...$ anchors and (?s) must do that work themselves."""

    @classmethod
    def setUpClass(cls):
        import re
        path = ROOT / ".claude" / "skills" / "agy-review" / "review-settings.json"
        perms = json.loads(path.read_text(encoding="utf-8"))["permissions"]
        def regexes(rules):
            return [re.compile(r[len("command(regex:"):-1]) for r in rules if r.startswith("command(regex:")]
        cls.allow, cls.deny = regexes(perms["allow"]), regexes(perms["deny"])

    def runs(self, cmd):
        return (any(r.search(cmd) for r in self.allow)
                and not any(r.search(cmd) for r in self.deny))

    def test_allows_read_only(self):
        for cmd in ("git status --short", "git diff 3f1a9c2...a1b2c3d", "git diff --stat master...a1b2c3d",
                    "git show a1b2c3d:src/delegate-mq/extras/util/Timer.cpp", "git log --oneline -5",
                    "git log a1b2c3d~1...a1b2c3d", "git branch --show-current",
                    "python scripts/check_rules.py", "python scripts/check_rules.py src/delegate-mq/delegate/Signal.h"):
            self.assertTrue(self.runs(cmd), cmd)

    def test_blocks(self):
        for cmd in ("python scripts/check_rules.py --write-baseline",
                    "rm -rf src git status", "git status > x", "git status $(touch x)",
                    'git diff --"output"=x', "git diff --output=x", "git diff --ext-diff",
                    "git branch --list --no-list -D x", "git status\nrm -rf src\ngit status",
                    "git checkout master", *BashGuard.OUTSIDE):
            self.assertFalse(self.runs(cmd), cmd)

    def test_deny_sees_multiline_commands(self):
        # (?s): a deny rule must match across newlines, not just the first line.
        cmd = "git status\ngit diff --output=x"
        self.assertTrue(any(r.search(cmd) for r in self.deny if "--output" in r.pattern))

    def test_mirror_matches(self):
        mirror = ROOT / ".agents" / "skills" / "agy-review" / "review-settings.json"
        src = ROOT / ".claude" / "skills" / "agy-review" / "review-settings.json"
        self.assertEqual(mirror.read_bytes(), src.read_bytes())


class ReviewModel(unittest.TestCase):
    def test_critical(self):
        paths = [
            "src/delegate-mq/port/os/freertos/Thread.cpp",
            "src/delegate-mq/extras/util/Timer.cpp",
            "src/delegate-mq/delegate/DelegateOpt.h",
            "src/delegate-mq/delegate/DelegateMQConfig_Default.h",
            "scripts/review_bash_guard.py",
            ".claude/agents/dmq-reviewer.md",
        ]
        self.assertEqual(review_model.critical(paths), sorted(paths))

    def test_usual(self):
        self.assertEqual(review_model.critical([
            "src/delegate-mq/delegate/Signal.h", "README.md", "example/sample-projects/x.cpp",
            "scripts/check_rules.py", ".claude/skills/dmq-library/SKILL.md",
        ]), [])

    def test_skill_review_settings_are_critical(self):
        self.assertEqual(review_model.critical([".claude/skills/claude-review/SKILL.md",
                                                ".agents/skills/agy-review/SKILL.md"]),
                         [".agents/skills/agy-review/SKILL.md", ".claude/skills/claude-review/SKILL.md"])

    def test_rejects_option_as_range(self):
        with self.assertRaises(ValueError):
            review_model.changed("--output=x")

    def hook(self, prompt, model="sonnet"):
        stdin = json.dumps({"tool_input": {"subagent_type": "dmq-reviewer", "model": model, "prompt": prompt}})
        return subprocess.run([sys.executable, str(HERE / "review_model.py"), "--hook"], input=stdin,
                              capture_output=True, text=True, cwd=ROOT).returncode

    def test_hook_uses_the_range_in_the_prompt(self):
        # d7b0106 changed every OS port's thread; a shallow CI checkout may not have it.
        commit = "d7b0106779f58226162ccc3ec66cfd274f6846db"
        if subprocess.run(["git", "cat-file", "-e", commit + "~1"], cwd=ROOT).returncode != 0:
            self.skipTest("history not available")
        prompt = f"Review the range {commit}~1...{commit}: git diff {commit}~1...{commit}."
        self.assertEqual(self.hook(prompt), 2)
        self.assertEqual(self.hook(prompt, model="opus"), 0)
        self.assertEqual(self.hook(prompt + " " + review_model.CHOSEN), 0)

    def test_hook_ignores_other_agents(self):
        stdin = json.dumps({"tool_input": {"subagent_type": "Explore", "prompt": "x"}})
        p = subprocess.run([sys.executable, str(HERE / "review_model.py"), "--hook"], input=stdin,
                           capture_output=True, text=True)
        self.assertEqual(p.returncode, 0)


def agy_usage(gemini_5h=0.94, gemini_weekly=0.98):
    """`agy usage --json` as agy 2026-12 prints it (trimmed)."""
    return {"status": "SUCCESS", "command": {"name": "usage", "data": {"groups": [
        {"name": "Gemini Models", "buckets": [
            {"id": "gemini-weekly", "window": "weekly", "remaining_fraction": gemini_weekly,
             "reset_time": "2026-12-20T13:07:33Z"},
            {"id": "gemini-5h", "window": "5h", "remaining_fraction": gemini_5h,
             "reset_time": "2026-12-13T18:16:38Z"}]},
        {"name": "Claude and GPT models", "buckets": [
            {"id": "3p-weekly", "window": "weekly", "remaining_fraction": 1},
            {"id": "3p-5h", "window": "5h", "remaining_fraction": 1}]}]}}}


class ReviewQuota(unittest.TestCase):
    def test_ok(self):
        self.assertEqual(review_quota.assess(agy_usage(), "gemini-4-neon-high"),
                         "ok Gemini Models: weekly 98%, 5h 94%")

    def test_low_names_the_window_and_reset(self):
        r = review_quota.assess(agy_usage(gemini_5h=0.04), "gemini-4-neon-high")
        self.assertEqual(r, "low Gemini Models: 5h 4% (resets 2026-12-13T18:16:38Z)")

    def test_critical_threshold_is_higher(self):
        usage = agy_usage(gemini_weekly=0.15)
        self.assertTrue(review_quota.assess(usage, "gemini-4-neon-high").startswith("ok "))
        self.assertTrue(review_quota.assess(usage, "gemini-4-neon-xhigh", critical=True).startswith("low "))

    def test_model_picks_the_group(self):
        usage = agy_usage(gemini_5h=0.01)
        self.assertTrue(review_quota.assess(usage, "claude-opus-5-5").startswith("ok Claude and GPT"))

    def test_unreadable_is_unknown(self):
        for usage, model in (({}, "gemini-4-neon-high"), ({"command": None}, "gemini-4-neon-high"),
                             (agy_usage(), "llama-4"),
                             ({"command": {"data": {"groups": []}}}, "gemini-4-neon-high"),
                             ({"command": {"data": {"groups": [{"name": "Gemini Models"}]}}}, "gemini-4-neon-high")):
            self.assertTrue(review_quota.assess(usage, model).startswith("unknown: "), (usage, model))

    def main_line(self, usage):
        import contextlib
        import io
        from unittest import mock
        out = io.StringIO()
        with mock.patch.object(review_quota, "read_usage", return_value=usage), \
                contextlib.redirect_stdout(out):
            code = review_quota.main(["gemini-4-neon-high"])
        return code, out.getvalue().strip()

    def test_any_output_shape_prints_unknown_never_a_traceback(self):
        for usage in ({"command": {"data": {"groups": None}}},
                      {"command": {"data": {"groups": ["x"]}}},
                      {"command": {"data": {"groups": [{"name": "Gemini Models", "buckets": ["x"]}]}}},
                      ["not", "a", "dict"], "agy not found on PATH"):
            code, line = self.main_line(usage)
            self.assertEqual(code, 0, usage)
            self.assertTrue(line.startswith("unknown: "), (usage, line))

    def test_agy_missing_or_inside_the_repository_is_not_run(self):
        from unittest import mock
        with mock.patch("shutil.which", return_value=None):
            self.assertEqual(review_quota.read_usage(), "agy not found on PATH")
        with mock.patch("shutil.which", return_value=str(ROOT / "agy.cmd")), \
                mock.patch("subprocess.run") as run:
            self.assertTrue(review_quota.read_usage().startswith("refusing to run "))
            run.assert_not_called()


class AgentCheck(unittest.TestCase):
    def run_hook(self, path, agy=False):
        args = [sys.executable, str(HERE / "agent_check.py")] + (["--agy"] if agy else [])
        event = {"toolCall": {"args": {"TargetFile": path}}} if agy else {"tool_input": {"file_path": path}}
        return subprocess.run(args, input=json.dumps(event), capture_output=True, text=True)

    def test_relative(self):
        self.assertEqual(agent_check.relative(str(ROOT / "src" / "delegate-mq" / "x.h")), "src/delegate-mq/x.h")
        self.assertEqual(agent_check.relative("src/delegate-mq/x.h"), "src/delegate-mq/x.h")
        self.assertIsNone(agent_check.relative(str(ROOT.parent / "elsewhere.h")))

    def test_clean_file_passes(self):
        p = self.run_hook(str(ROOT / "src" / "delegate-mq" / "delegate" / "Signal.h"))
        self.assertEqual((p.returncode, p.stderr), (0, ""))
        p = self.run_hook(str(ROOT / "src" / "delegate-mq" / "delegate" / "Signal.h"), agy=True)
        self.assertEqual(json.loads(p.stdout), {})

    def test_rule_break_reported(self):
        bad = ROOT / "src" / "delegate-mq" / "delegate" / f"ZzAgentCheckTest{os.getpid()}.h"
        bad.write_text('#include <iostream>\n#include <vector>\nstd::vector<int> v;\n', encoding="utf-8")
        try:
            p = self.run_hook(str(bad))
            self.assertEqual(p.returncode, 2)
            self.assertIn(bad.name, p.stderr)
            self.assertIn("(NEW)", p.stderr)
            p = self.run_hook(str(bad), agy=True)
            self.assertEqual(p.returncode, 0)
            self.assertIn(bad.name, json.loads(p.stdout)["overwriteResult"])
        finally:
            bad.unlink()

    def test_other_files_and_bad_input_pass(self):
        self.assertEqual(self.run_hook(str(ROOT / "README.md")).returncode, 0)
        p = subprocess.run([sys.executable, str(HERE / "agent_check.py")], input="not json",
                           capture_output=True, text=True)
        self.assertEqual(p.returncode, 0)


class CheckRulesFiles(unittest.TestCase):
    def test_file_argument_narrows_the_run(self):
        p = subprocess.run([sys.executable, str(HERE / "check_rules.py"), "src/delegate-mq/delegate/Signal.h"],
                           cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stdout)
        self.assertIn("check_rules: 1 files", p.stdout)

    def test_relative_to_another_directory(self):
        p = subprocess.run([sys.executable, str(HERE / "check_rules.py"),
                            ROOT.name + "/src/delegate-mq/delegate/Signal.h"],
                           cwd=ROOT.parent, capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stdout)
        self.assertIn("check_rules: 1 files", p.stdout)

    def test_unknown_path_fails(self):
        for arg in ("src/delegate-mq/delegate", "src/delegate-mq/delegate/NoSuch.h", "README.md"):
            p = subprocess.run([sys.executable, str(HERE / "check_rules.py"), arg],
                               cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(p.returncode, 2, arg)

    def test_header_doc(self):
        sys.path.insert(0, str(HERE))
        import check_rules
        findings = []
        check_rules.check_header_doc("x.h", "#ifndef X_H\n#define X_H\n// x.h\n#endif\n", findings)
        self.assertEqual([f[2] for f in findings], ["header-doc"])
        findings = []
        check_rules.check_header_doc("x.h", "#ifndef X_H\n#define X_H\n/// @file x.h\n#endif\n", findings)
        self.assertEqual(findings, [])


if __name__ == "__main__":
    os.chdir(ROOT)
    unittest.main()
