"""
Tests for scripts/agent_guard.py, the hook that stops AI agents running git and gh commands
that destroy work, history or privacy, or that change develop or master outside a pull request.
Standard library only; CI runs it in rules.yml.

Usage:
    python scripts/test_agent_guard.py
"""

import io
import json
import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import agent_guard as guard  # noqa: E402

REAL_BRANCH = guard.current_branch
REAL_IS_BRANCH = guard.is_branch

# Commands, grouped by what the guard must say about them. Most were found in reviews of the
# guard (agy and Claude, several rounds): each is a form an earlier version got wrong.

BLOCKED = ['git push --force origin develop',
 'git push -f',
 'git push --force-with-lease',
 'git push origin +feature/x',
 'git push origin :develop',
 'git push origin --delete feature/x',
 'git push --mirror',
 'git reset --hard HEAD~1',
 'cd src && git reset --hard',
 'git clean -fdx',
 'git clean --force',
 'git checkout -- .',
 'git checkout .',
 'git checkout -f develop',
 'git restore .',
 'git restore --staged --worktree .',
 'git stash drop',
 'git stash clear',
 'git branch -D develop',
 'git branch -d master',
 'git branch -m master old',
 'git commit --no-verify -m x',
 'git commit -n -m x',
 'git push --no-verify',
 'git -c core.hooksPath=/dev/null commit -m x',
 'git config core.hooksPath .git/hooks',
 'git config --unset core.hooksPath',
 'gh repo edit DelegateMQ/DelegateMQ --visibility public',
 '"/c/Program Files/GitHub CLI/gh.exe" repo delete DelegateMQ/DelegateMQ',
 'gh repo archive DelegateMQ/DelegateMQ',
 'git push \\\n  --force origin develop',
 'git push `\r\n  --force origin develop',
 'gh repo edit DelegateMQ/DelegateMQ ^\n  --visibility public',
 '"C:\\Program Files\\GitHub CLI\\gh.exe" repo delete DelegateMQ/DelegateMQ',
 '& "C:\\Program Files\\Git\\cmd\\git.exe" reset --hard',
 'git -C ../other reset --hard',
 'git branch -f develop HEAD~3',
 'git checkout -B develop HEAD~3',
 'git switch -C develop HEAD~3',
 'git switch -f develop',
 'git switch --discard-changes develop',
 'git checkout -qf develop',
 'git checkout -- ./',
 'git restore ./',
 'git restore :/',
 'git restore --staged -W .',
 'git -c core.hooksPath= commit -m x',
 'git -c core.hooksPath="" commit -m x',
 'git config core.hooksPath ""',
 'git config unset core.hooksPath',
 'git config --unset --local core.hooksPath',
 'git config --remove-section core',
 'git -c clean.requireForce=false clean -dx',
 'gh api -X DELETE repos/DelegateMQ/DelegateMQ',
 'gh api --method=PATCH repos/DelegateMQ/DelegateMQ -f private=false',
 'gh api repos/DelegateMQ/DelegateMQ -F private=false',
 'gh api -XDELETE repos/DelegateMQ/DelegateMQ/git/refs/heads/develop',
 'git checkout -- .\\',
 'git restore .\\',
 'gh api repos/DelegateMQ/DelegateMQ -Fprivate=false',
 'gh api graphql -fquery=mutation',
 'git -ccore.hooksPath=/dev/null commit -m x',
 'git -cclean.requireForce=false clean -dx',
 'git config remove-section core',
 'GIT_DIR=/tmp/git git reset --hard',
 'GH_REPO=owner/git gh repo delete owner/git',
 'git commit -nm x',
 'bash -c "git push --force"',
 "sh -c 'git reset --hard'",
 'cmd /c "git reset --hard"',
 'powershell -Command "git reset --hard"',
 'iex "git reset --hard"',
 '`git reset --hard`',
 'g\\it reset --hard',
 'git reset --h`ard',
 'g^it reset --hard',
 'git reset --ha\\\nrd',
 "echo it\\'s;git reset --hard",
 'echo "a`"b";git reset --hard',
 'env -C /tmp/git git reset --hard',
 'sudo -u git git push --force',
 'git.cmd reset --hard',
 'git push --force-with',
 'git reset --har',
 'git commit --no-verif',
 'git push --mirr',
 'git clean --forc',
 'git push --del origin x',
 'git branch --del develop',
 'git config --unse core.hooksPath',
 'git update-ref -d refs/heads/develop',
 'git update-ref refs/heads/develop HEAD~1',
 'git fetch . +HEAD~1:develop',
 'git fetch -f origin x:develop',
 'X=/dev/null git --config-env core.hooksPath=X commit -m x',
 'git --config-env=core.hooksPath=X commit -m x',
 'GIT_CONFIG_PARAMETERS=x git commit -m x',
 'GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=core.hooksPath GIT_CONFIG_VALUE_0=/dev/null git commit -m x',
 'git -c alias.x="reset --hard" x',
 "git config alias.p 'push --force'",
 'git -c clean.requireForce=0 clean -dx',
 'git config clean.requireForce false',
 'git -c remote.origin.mirror=true push origin',
 'git config remote.origin.push +refs/heads/*:refs/heads/*',
 'git config --rename-section core x',
 'git config rename-section core x',
 'git --attr-source HEAD reset --hard',
 'git clean -f -n --no-dry-run',
 'git restore --staged --no-staged .',
 'git restore -sStage .',
 'git checkout -- .//',
 'git restore ././',
 'git restore src/..',
 'git restore ":(top)."',
 'git restore ./*',
 'gh api -sX DELETE repos/o/r',
 'gh api -iF private=false repos/o/r',
 'gh api -X DELETE repos/o/r --template -XGET',
 'gh alias set del "repo delete"',
 'gh api graphql -F query=@q.graphql',
 'git log -1 HEAD^\ngit reset --hard HEAD^',
 'Set-Location C:\\Projects\\delegatemq\\\ngit push --force',
 'x=`git rev-parse HEAD`\ngit reset --hard $x',
 "gh api graphql -f query='\n  mutation { deleteRepository(input: {}) { x } }'",
 'gh api graphql -f query="$(cat m.graphql)"',
 'git config -f .git/config core.hooksPath /dev/null',
 'git log --grep=#12; git reset --hard',
 'git submodule foreach git reset --hard',
 'git rebase -x "git reset --hard" HEAD~3',
 '& {git reset --hard}',
 'C:\\Windows\\System32\\cmd.exe /c "git reset --hard"',
 '"C:\\Program Files\\Git\\bin\\bash.exe" -c "git push --force"',
 'git restore .\\*',
 'git restore src\\..',
 'git restore "**"',
 'git config --file .git/config --unset core.hooksPath',
 "git config -f .git/config alias.p 'push --force'",
 'gh api -X=DELETE repos/DelegateMQ/DelegateMQ',
 "gh api graphql -f query='query { viewer { login } }' -f query='mutation { x }'",
 'git switch --force-cre=develop',
 'git switch HEAD~1 --force-create develop',
 'git restore -S --no-worktree -W .',
 'git reset 2>/dev/null --hard',
 'git push 2>&1 --force',
 'gh api 2>/dev/null -X DELETE repos/DelegateMQ/DelegateMQ',
 'git fetch origin +refs/heads/*:refs/heads/*',
 'git fetch --refmap=+HEAD~1:develop origin',
 'out="$(gh api -X DELETE repos/DelegateMQ/DelegateMQ)"',
 'echo "$(git push --force)"',
 'res=`git reset --hard`',
 'git rm -rf .',
 'git rm -f :/',
 'git reflog expire --expire=now --all',
 'git gc --prune=now',
 'git prune',
 'git filter-branch --tree-filter x HEAD',
 'git remote add --mirror=push backup https://example.com/x.git',
 'gh issue delete 12',
 'gh release delete v1.0 --cleanup-tag',
 'gh secret delete TOKEN',
 'gh pr merge 60 --merge --admin',
 'git update-ref -m "reset" refs/heads/develop HEAD~1',
 'git update-ref -m "drop" -d refs/heads/develop',
 'gh api graphql -f query="`cat m.graphql`"',
 'gh api graphql -f query="$(cat m.graphql)"',
 'gh pr merge 60 --merge --admin=true',
 'gh release delete-asset v1.0 app.zip',
 'gh project item-delete 1 --owner o --id x',
 'gh repo deploy-key delete 12',
 'git rebase --exe="git reset --hard" HEAD~3',
 'git rebase -qx "git reset --hard" HEAD~3',
 'git config --fil .git/config core.hooksPath /dev/null',
 'out="$(git reset --hard $(git rev-parse HEAD))"',
 'out="$(gh api -X DELETE repos/DelegateMQ/DelegateMQ -q \'select(.a == 1)\')"',
 "gh api \\\n  graphql -f query='# read\n  mutation { deleteRepository(input: {}) { x } }'",
 'Write-Output "hello`n$(git reset --hard)"',
 'Write-Output "done`n"; out="$(git push --force)"',
 'echo "$(echo "$(echo "$(bash -c \'git reset --hard\')")")"',
 'gh api graphql -f query=" `cat m.graphql`"',
 'gh api graphql -f query="\n  $(cat m.graphql)"',
 'out="$(echo \')\'; git reset --hard)"',
 'gh issue -R o/r delete 5',
 'git commit -m "$(cat <<\'EOF\'\nDon\'t block reads\nEOF\n)" && echo "$(git reset --hard)"']

PASSES = ['git push -q -u origin feature/dev-setup',
 'git push',
 'git fetch --prune',
 'git reset HEAD src/x.py',
 'git reset --soft HEAD~1',
 'git checkout -- .githooks/pre-commit',
 'git checkout develop',
 'git restore --staged .',
 'git restore src/x.py',
 'git stash',
 'git stash pop',
 'git branch -d feature/old',
 'git branch --show-current',
 'git commit -q -F msg.txt',
 "git commit -am 'fix'",
 'git config core.hooksPath',
 'git clean -n',
 'git switch -q -c feature/x',
 'git diff develop...HEAD --stat',
 'gh pr create --base develop --head feature/x',
 'gh pr merge 29 --merge',
 'gh repo view DelegateMQ/DelegateMQ --json visibility',
 "grep -rn 'reset --hard' docs",
 'git grep -n "commit" -- . ":(exclude)third_party/*"',
 'git grep -n "push" -- . ":(exclude)third_party/*"',
 'git log -n 5 -- .githooks/pre-commit',
 'git commit -F push-msg.txt',
 'git commit -F clean-msg.txt',
 'git branch -d feature/push-fix',
 'git branch -d feature/develop-setup',
 'git restore -S .',
 'git switch develop',
 'git switch -c feature/main-ui',
 'git clean -fn',
 'git -C ../other status',
 '"C:\\Program Files\\GitHub CLI\\gh.exe" pr checks 29',
 'gh api repos/DelegateMQ/DelegateMQ/pulls',
 'gh api -X GET repos/DelegateMQ/DelegateMQ/commits -f per_page=5',
 'gh repo view DelegateMQ/DelegateMQ',
 "git commit -m 'unbalanced quote",
 'git commit -m"add notes"',
 'git commit -Fnotes.txt',
 'git commit -m "-note"',
 'git checkout -bfeature/x',
 'git switch -cfeature/x',
 'git push -ofoo',
 'git log -n5 --oneline',
 'git checkout -B feature/x',
 'git checkout -B feature/x develop',
 'git switch -C feature/x develop',
 'git switch --force-create feature/x develop',
 'git branch -f feature/x develop',
 'git branch -c develop feature/x',
 'git commit -uno -m x',
 'git commit -S -m x',
 "gh api graphql -f query='query { viewer { login } }'",
 'git fetch origin develop:develop',
 'git config --get alias.x',
 'git -C C:/p/delegatemq status',
 'bash -c "git status"',
 'git push --follow-tags',
 'git log --no-walk',
 'git merge --no-ff feature/x',
 "git commit -m 'bash -c git reset --hard'",
 'git update-ref refs/heads/feature/x develop',
 'git log --grep=#12 --oneline',
 "git rebase -x 'python -m pytest -q' HEAD~3",
 'grep -rn "git reset --hard" src/cmd',
 'git grep -n "git reset --hard" -- path/to/sh',
 'gh issue create --title "bash" --body "hook blocks git reset --hard"',
 'git commit --message "-new test"',
 'git stash -m "drop"',
 'git status 2>/dev/null',
 'git fetch origin +refs/heads/*:refs/remotes/origin/*',
 'git rm -r --cached .',
 'git rm src/old.py',
 'git gc',
 'git remote add upstream https://example.com/x.git',
 'gh pr comment 60 --body "delete this line"',
 'out=$(git rev-parse HEAD)',
 'gh issue list --search delete',
 'gh pr list --label delete',
 'gh search issues delete --repo o/r',
 'gh pr create --title delete --body x',
 'gh api --jq delete repos/DelegateMQ/DelegateMQ',
 'gh pr merge 60 --merge --admin=false',
 "gh api graphql -f query='\n  query { viewer { login } }'",
 "gh pr comment 60 --body 'Never run `git push --force`'",
 "git commit -m 'Document `git clean -f` in git-workflow.md'",
 'git config core.editor -- -x',
 'git update-ref -m develop refs/heads/feature/x HEAD']

MAIN_BLOCKED = [('feature/x', 'git push origin develop'),
 ('feature/x', 'git push origin HEAD:develop'),
 ('feature/x', 'git push origin feature/x:refs/heads/master'),
 ('feature/x', 'git push --all'),
 ('develop', 'git push'),
 ('develop', 'git push -u origin'),
 ('develop', 'git push -u origin HEAD'),
 ('master', 'git commit -m x'),
 ('develop', 'git commit -F msg.txt'),
 ('develop', 'git cherry-pick abc123'),
 ('develop', 'git merge feature/x'),
 ('feature/x', 'git checkout develop && git commit -m x'),
 ('feature/x', 'git switch develop; git push')]

BRANCH_PASSES = [('feature/x', 'git push -u origin feature/x'),
 ('feature/x', 'git push'),
 ('develop', 'git push origin v1.2.0'),
 ('feature/x', 'git commit -m x'),
 ('develop', 'git checkout -b feature/y && git add a.py && git commit -m x'),
 ('develop', 'git switch -c feature/y; git commit -F msg.txt'),
 ('develop', 'git pull --ff-only origin develop'),
 ('develop', 'git merge --ff-only origin/develop'),
 ('develop', 'git checkout -q develop && git pull -q --ff-only origin develop'),
 ('', 'git commit -m x')]

VARIABLES = ['G="/c/Program Files/GitHub CLI/gh.exe"; "$G" api -X DELETE repos/DelegateMQ/DelegateMQ/issues/66',
 'G="/c/Program Files/GitHub CLI/gh.exe"; "$G" issue delete 5',
 'F=--force; git push $F',
 'F=--hard && git reset ${F}']

SUB_ISSUES = ['gh api -X POST repos/DelegateMQ/DelegateMQ/issues/66/sub_issues -F sub_issue_id=123',
 'gh api -X PATCH repos/DelegateMQ/DelegateMQ/issues/66/sub_issues/priority -F sub_issue_id=1 -F '
 'before_id=2',
 'G="/c/Program Files/GitHub CLI/gh.exe"; "$G" api -X POST '
 'repos/DelegateMQ/DelegateMQ/issues/66/sub_issues -F sub_issue_id=1']

SUB_ISSUE_VARIABLE = ['gh api -X POST repos/DelegateMQ/DelegateMQ/issues/$1/sub_issues -F sub_issue_id=1',
 'for n in 66 117; do gh api -X POST repos/DelegateMQ/DelegateMQ/issues/$n/sub_issues -F sub_issue_id=1; '
 'done']

MAIN_BLOCKED_2 = [('feature/x', 'git push origin heads/develop'),
 ('feature/x', "git push origin 'refs/heads/*:refs/heads/*'"),
 ('develop', 'git push origin @'),
 ('develop', 'git switch - && git commit -m x'),
 ('feature/x', 'git checkout -t origin/develop && git commit -m x'),
 ('develop', 'git checkout README.md && git commit -m x'),
 ('develop', 'git merge --continue'),
 ('develop', 'git am --skip'),
 ('develop', 'git cherry-pick --skip'),
 ('develop', 'git checkout @{-1} && git commit -m x'),
 ('feature/x', 'git checkout --orphan develop && git push -u origin HEAD'),
 ('feature/x', 'B=develop; C=$B; git push origin $C'),
 ('feature/x', 'B=develop; git push origin $B; B=x')]

BRANCH_PASSES_2 = [('develop', 'git cherry-pick --abort'),
 ('develop', 'git revert --quit'),
 ('develop', 'git am --abort'),
 ('master', 'git push origin --tags'),
 ('feature/x', "git push origin 'refs/tags/*'"),
 ('develop', 'git switch --detach develop && git commit -m x'),
 ('develop', 'B=x; git push origin $B; B=develop'),
 ('feature/x', 'gh api -X POST repos/{owner}/{repo}/issues/66/sub_issues -F sub_issue_id=1')]

ON_DEVELOP_BLOCKED = ['git commit --qu -m x',
 'git commit -m x; echo "$(git switch -c feature/y)"',
 'git log -1 HEAD^\ngit commit -m x\ngit switch -c feature/y']

NESTED_SWITCH = ['git commit -m "$(git switch develop)"', 'bash -c "git switch develop" && git commit -m x']

NO_SWITCH = ['git checkout gone.py && git commit -m x',
 'git checkout HEAD && git commit -m x',
 'git checkout @ && git commit -m x']


def _on(branch):
    """Run with the checked-out branch set to `branch`."""
    return mock.patch.object(guard, "current_branch", lambda: branch)


def _git(*args, cwd=None):
    subprocess.run(["git", *args], cwd=cwd, check=True, capture_output=True)


class GuardTest(unittest.TestCase):
    """The checked-out branch matters to the push and commit rules: tests choose it, so they pass
    the same on a feature branch and on CI's develop. Which words are branches too: CI's shallow
    checkout knows few."""

    def setUp(self):
        for name, value in (("current_branch", lambda: "feature/x"),
                            ("is_branch", lambda name: name.startswith(("feature/", "fix/")))):
            patcher = mock.patch.object(guard, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def run_hook(self, event, argv):
        text = event if isinstance(event, str) else json.dumps(event)
        out, err = io.StringIO(), io.StringIO()
        with mock.patch("sys.stdin", io.StringIO(text)), mock.patch("sys.stdout", out), \
                mock.patch("sys.stderr", err):
            code = guard.main(argv)
        return code, out.getvalue(), err.getvalue()


class Destructive(GuardTest):
    def test_destructive_git_is_blocked(self):
        for command in BLOCKED:
            with self.subTest(command=command):
                self.assertTrue(guard.git_danger(command))
                self.assertIn("Blocked by scripts/agent_guard.py", guard.reason_for(command))

    def test_everyday_git_passes(self):
        for command in PASSES:
            with self.subTest(command=command):
                self.assertIsNone(guard.reason_for(command))

    def test_variables_set_in_the_line_are_seen_through(self):
        for command in VARIABLES:
            with self.subTest(command=command):
                self.assertTrue(guard.reason_for(command))
        self.assertIn("force push", guard.reason_for('F=--force-with-lease; G="$F"; git push origin $G'))

    def test_attaching_an_issue_to_a_parent_passes(self):
        for command in SUB_ISSUES:
            with self.subTest(command=command):
                self.assertIsNone(guard.reason_for(command))

    def test_a_sub_issue_link_with_a_variable_says_how_to_write_it(self):
        for command in SUB_ISSUE_VARIABLE:
            with self.subTest(command=command):
                self.assertIn("number written out", guard.reason_for(command) or "")

    def test_other_gh_api_writes_stay_blocked(self):
        self.assertTrue(guard.reason_for("gh api -X POST repos/DelegateMQ/DelegateMQ/issues/66/comments -f body=x"))
        self.assertTrue(guard.reason_for("gh api -X DELETE repos/DelegateMQ/DelegateMQ/issues/66/sub_issue -F sub_issue_id=1"))


class Limits(GuardTest):
    def test_checks_stay_fast(self):
        # A hook that times out lets the command through in agy.
        start = time.perf_counter()
        for text in ("git commit -m " + "x" * 20000, "echo " + "git " * 4000, "gh api " * 3000,
                     "gh " * 1000 + "api " * 1000, "git submodule foreach " * 12 + "git status",
                     "echo $(" * 50 + "x" + ")" * 50):
            guard.reason_for(text)
        self.assertLess(time.perf_counter() - start, 2)

    def test_too_deep_or_too_long_is_blocked(self):
        self.assertTrue(guard.reason_for("git submodule foreach " * 6 + "git status"))
        self.assertIsNone(guard.reason_for("git status; git log -1"))
        with mock.patch.object(guard, "BUDGET", 1000):
            self.assertTrue(guard.reason_for("echo x; " * 200))

    def test_long_markdown_message_passes(self):
        body = "\n".join(f"- Parser fix (see #{n}) & tests (a) (b); also `x{n}`" for n in range(80))
        self.assertIsNone(guard.reason_for(f"gh pr create --title x --body \"$(cat <<'EOF'\n{body}\nEOF\n)\""))
        self.assertIsNone(guard.reason_for(f"git commit -m \"$(cat <<'EOF'\n{body}\nEOF\n)\""))

    def test_variable_expansion_cannot_blow_up(self):
        start = time.perf_counter()
        reason = guard.reason_for("A=" + "x" * 15000 + "; " + "echo $A " * 2000)
        self.assertIn("too long", reason or "")
        self.assertLess(time.perf_counter() - start, 2)


class Hook(GuardTest):
    def test_claude_contract(self):
        code, _, err = self.run_hook({"tool_input": {"command": "git reset --hard"}}, [])
        self.assertEqual(code, 2)
        self.assertIn("reset --hard", err)
        code, _, err = self.run_hook({"tool_input": {"command": "git status"}}, [])
        self.assertEqual((code, err), (0, ""))

    def test_agy_contract(self):
        event = {"toolCall": {"name": "run_command", "args": {"CommandLine": "git reset --hard"}}}
        code, out, _ = self.run_hook(event, ["--agy"])
        self.assertEqual((code, json.loads(out)["decision"]), (0, "deny"))
        # No objection must be no output: "allow" approves the command over the session's own
        # permission rules, and agy reads {} as a deny.
        event["toolCall"]["args"]["CommandLine"] = "git status"
        self.assertEqual(self.run_hook(event, ["--agy"])[:2], (0, ""))

    def test_unreadable_input_blocks(self):
        self.assertEqual(self.run_hook("not json", [])[0], 2)
        self.assertEqual(json.loads(self.run_hook("not json", ["--agy"])[1])["decision"], "deny")

    def test_monitor_is_checked_and_both_agents_wired(self):
        self.assertEqual(self.run_hook({"tool_input": {"command": "git reset --hard"}}, [])[0], 2)
        websocket = {"tool_input": {"ws": {"url": "wss://x"}, "description": "x"}}
        self.assertEqual(self.run_hook(websocket, [])[0], 0)     # a WebSocket monitor runs no shell
        settings = json.loads((ROOT / ".claude" / "settings.json").read_text(encoding="utf-8"))
        matchers = [h["matcher"] for h in settings["hooks"]["PreToolUse"]
                    if "agent_guard.py" in h["hooks"][0]["command"]]
        self.assertTrue(matchers and {"Bash", "PowerShell", "Monitor"} <= set(matchers[0].split("|")))
        hooks = json.loads((ROOT / ".agents" / "hooks.json").read_text(encoding="utf-8"))
        agy = [h for group in hooks.values() for h in group.get("PreToolUse", [])
               if "agent_guard.py --agy" in h["hooks"][0]["command"]]
        self.assertTrue(agy and agy[0]["matcher"] == "run_command")

    def test_agy_json_encoded_command_is_checked(self):
        event = {"toolCall": {"name": "run_command", "args": {"CommandLine": json.dumps("git reset --hard")}}}
        self.assertEqual(json.loads(self.run_hook(event, ["--agy"])[1])["decision"], "deny")
        # Only the decoded form: the encoded one reads quoted text as bare words.
        event["toolCall"]["args"]["CommandLine"] = json.dumps('grep -rn "git reset --hard HEAD" docs')
        self.assertEqual(self.run_hook(event, ["--agy"])[1], "")


class PullRequestsOnly(GuardTest):
    def test_develop_and_master_change_only_through_a_pull_request(self):
        for branch, command in MAIN_BLOCKED + MAIN_BLOCKED_2:
            with self.subTest(branch=branch, command=command), _on(branch):
                self.assertIn("pull request", guard.reason_for(command) or "")

    def test_feature_branch_work_passes(self):
        for branch, command in BRANCH_PASSES + BRANCH_PASSES_2:
            with self.subTest(branch=branch, command=command), _on(branch):
                self.assertIsNone(guard.reason_for(command))

    def test_forms_blocked_on_develop(self):
        for command in ON_DEVELOP_BLOCKED + NO_SWITCH:
            with self.subTest(command=command), _on("develop"):
                self.assertIn("pull request", guard.reason_for(command) or "")

    def test_a_nested_switch_onto_develop_counts(self):
        for command in NESTED_SWITCH:
            with self.subTest(command=command):
                self.assertIn("pull request", guard.reason_for(command) or "")

    def test_checkout_of_files_or_a_branch(self):
        with _on("feature/x"):
            self.assertIsNone(guard.reason_for("git checkout develop src/a.cpp && git commit -m x"))
        with _on("develop"):
            self.assertIsNone(guard.reason_for("git checkout feature/y && git commit -m x"))

    def test_a_folder_given_by_gitdir_is_left_to_github(self):
        """GIT_DIR is not followed (CLAUDE.md, "Git"): pinned so a change to that is deliberate."""
        with _on("feature/x"):
            self.assertIsNone(guard.reason_for("GIT_DIR=../develop-worktree/.git git commit -m x"))

    def test_the_block_names_the_folder_rule(self):
        with _on("develop"):
            self.assertIn("folder the command runs in", guard.reason_for("git commit -m x"))

    def test_git_is_asked_once_per_line(self):
        calls = []
        with mock.patch.object(guard, "current_branch", lambda: calls.append(1) or "feature/x"):
            self.assertIsNone(guard.reason_for("B=x; git commit -m $B && git push && git commit --amend -m y"))
        self.assertEqual(len(calls), 1)


class RealGit(GuardTest):
    """Against a real repository in a temporary folder."""

    def setUp(self):
        super().setUp()
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = tmp.name

    def test_the_branch_comes_from_the_agents_folder(self):
        repo = os.path.join(self.tmp, "repo")
        _git("init", "-q", "-b", "develop", repo)
        with mock.patch.object(guard, "_cwd", [repo]):
            self.assertEqual(REAL_BRANCH(), "develop")
        event = {"tool_input": {"command": "git commit -m x"}, "cwd": repo}
        with mock.patch.object(guard, "current_branch", REAL_BRANCH):
            self.assertEqual(self.run_hook(event, [])[0], 2)

    def test_is_branch_matches_exact_names(self):
        """for-each-ref matches prefixes (docs finds docs/update): is_branch must not."""
        _git("init", "-q", "-b", "develop", self.tmp)
        _git("-c", "user.name=t", "-c", "user.email=t@example.com", "commit", "-q", "--allow-empty",
             "-m", "x", cwd=self.tmp)
        _git("branch", "docs/update", cwd=self.tmp)
        with mock.patch.object(guard, "_cwd", [self.tmp]):
            self.assertIs(REAL_IS_BRANCH("docs/update"), True)
            self.assertIs(REAL_IS_BRANCH("docs"), False)
            self.assertIs(REAL_IS_BRANCH("gone.cpp"), False)

    def test_agy_uses_the_commands_own_folder(self):
        _git("init", "-q", "-b", "develop", os.path.join(self.tmp, "repo"))
        event = {"toolCall": {"args": {"CommandLine": "git commit -m x", "Cwd": "repo"}},
                 "workspaceRoots": [self.tmp]}
        with mock.patch.object(guard, "current_branch", REAL_BRANCH):
            self.assertIn("deny", self.run_hook(event, ["--agy"])[1])

    def test_git_lookups_stop_at_the_time_limit(self):
        """Past LOOKUP_SECONDS for the line, the branch is unknown: a commit is blocked."""
        _git("init", "-q", "-b", "feature/x", self.tmp)
        with mock.patch.object(guard, "current_branch", REAL_BRANCH), \
                mock.patch.object(guard, "_cwd", [self.tmp]):
            self.assertIsNone(guard.reason_for("git commit -m x"))
            with mock.patch.object(guard, "LOOKUP_SECONDS", 0):
                self.assertTrue(guard.reason_for("git commit -m x"))
                self.assertIsNone(guard.reason_for("git status"))


# Folder changes, from the agent's folder on develop: these follow to the other repository, on
# a feature branch.
FOLLOWED = [
    "cd ../other && git commit -q -F msg.txt && git push -q -u origin feature/31-x",
    "cd ../other; git commit -m x",
    "pushd ../other && git commit -m x",
    "Set-Location -Path ../other; git commit -m x",
    "git -C ../other commit -m x",
    "cd ../other && git switch -c feature/y && git commit -m x",
    'cd ../other && git commit -m "$(cat msg.txt)"',     # a message from a file, after the cd
    "git -C .. -C other commit -m x",                    # -C a -C b is a/b
]
# ...and these stay at home, on develop: the other repository is on develop too, or the guard
# can't be sure where the line goes.
NOT_FOLLOWED = [
    "cd ../other-dev && git commit -m x",
    "git -C ../other-dev push",
    "cd ../other && cd ../other-dev && git commit -m x", # only the first cd is followed
    "cd ../other && git commit -m x; cd ../home; git commit -m y",
    "cd $REPO && git commit -m x",                       # a folder that can't be known
    "cd - && git commit -m x",
    "cd ../gone; git commit -m x",                       # the cd fails: still at home
    "(cd ../other && git commit -m x); git commit -m y",     # the subshell's cd stays inside
    'bash -c "cd ../other" && git commit -m y',
    "git -C ../other commit -m x && git commit -m y",    # -C is for that command only
    "git -C ../other switch develop && git -C ../other commit -m x",
    "cd $REPO && cd ../other && git commit -m x",
    "pushd ../other && popd && git commit -m x",
    "cd ../other || git commit -m x",
    "cd ../other & git commit -m x",
    "cd && git commit -m x",
    "cd -P ../other && git commit -m x",
    "Set-Location -Path:../other; git commit -m x",
    "{ cd ../other; git commit -m x; }",
    "if true; then cd ../other; fi; git commit -m x",
    "git status && cd ../other && git commit -m x",      # not the first command
    "A=1 || cd ../other; git commit -m x",               # the cd never runs
    "A=1 | cd ../other; git commit -m x",                # the cd runs in a pipeline's subshell
    "A=$(false) && cd ../other; git commit -m x",
    "FOO=1 cd ../other; git commit -m x",                # PowerShell fails on FOO=1 cd
]
# From the agent's folder on a feature branch: each line reaches develop.
REACHES_DEVELOP = [
    "git switch develop && cd src && git commit -m x",   # the switch happened here, not on disk
    "git switch develop && git -C src commit -m x",
    'git commit -m "$(git -C . switch develop)"',
    'echo "$(git -C . switch develop)" && git commit -m x',
    "git switch -c feature/y && git -C . switch develop && git commit -m x",
    'cd ../other-dev && out="$(git commit -m x)"',       # $(...) runs after the cd
    'echo foo^\ncd ../other-dev && out="$(git commit -m x)"',   # a cd behind a continuation
    "git worktree add ../wt develop && cd ../wt && git commit -m x",   # no such folder yet
    "git worktree add ../wt develop && git -C ../wt commit -m x",
    "c\\d ../other-dev && git commit -m x",              # an escaped cd
    "c`d ../other-dev && git commit -m x",
    "command -p cd ../other-dev && git commit -m x",
    "builtin -- cd ../other-dev && git commit -m x",
    "if true; then X=1 cd ../other-dev && git commit -m x; fi",
    "ForEach-Object { cd ../other-dev }; git commit -m x",
    "Microsoft.PowerShell.Management\\Set-Location ../other-dev && git commit -m x",
]


class Folders(GuardTest):
    """The branch of the folder a command runs in: the agent's, git -C's, or a plain first cd's
    (agent_guard.git_danger). Real repositories: home (develop, with src/), other (a feature
    branch), other-dev (develop)."""

    def setUp(self):
        super().setUp()
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name).resolve()
        self.home = str(self.tmp / "home")
        _git("init", "-q", "-b", "develop", self.home)
        (self.tmp / "home" / "src").mkdir()
        _git("init", "-q", "-b", "feature/31-x", str(self.tmp / "other"))
        _git("init", "-q", "-b", "develop", str(self.tmp / "other-dev"))
        for name, value in (("current_branch", REAL_BRANCH), ("_cwd", [self.home])):
            patcher = mock.patch.object(guard, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def test_a_cd_to_another_repository_follows_its_branch(self):
        """A commit in another repository, on its feature branch, was blocked because the
        agent's own folder was on develop."""
        for command in FOLLOWED:
            with self.subTest(command=command):
                self.assertIsNone(guard.reason_for(command))
                self.assertEqual(guard._cwd[0], self.home)     # the next command starts at home

    def test_develop_is_still_blocked_wherever_the_line_goes(self):
        for command in NOT_FOLLOWED:
            with self.subTest(command=command):
                self.assertIn("pull request", guard.reason_for(command) or "")

    def test_a_line_that_reaches_develop_from_a_feature_branch_is_blocked(self):
        _git("symbolic-ref", "HEAD", "refs/heads/feature/x", cwd=self.home)
        self.assertIsNone(guard.reason_for("git commit -m x"))          # home itself is fine
        for command in REACHES_DEVELOP:
            with self.subTest(command=command):
                self.assertIn("pull request", guard.reason_for(command) or "")
        # git -C keeps a backslash; switch -C does not (bash reads de\velop as develop).
        self.assertIn("discarding", guard.reason_for("git switch -C de\\velop HEAD~1"))

    def test_git_bash_drive_paths(self):
        other = str(self.tmp / "other").replace("\\", "/")
        if os.name == "nt" and other[1] == ":":
            bash = "/" + other[0].lower() + other[2:]
            self.assertIsNone(guard.reason_for(f"cd {bash} && git commit -m x"))
            # PowerShell can't read /c/...: after ; the commit would run at home, on develop
            self.assertIn("pull request", guard.reason_for(f"cd {bash}; git commit -m x"))
            # /Projects/... without a drive: Git Bash looks under its own root
            self.assertIn("pull request", guard.reason_for(f"cd {other[2:]} && git commit -m x"))
        self.assertIsNone(guard.reason_for(f'cd "{other}" && git commit -m x'))

    def test_the_line_restarts_at_home_for_each_reading(self):
        """reason_for reads a line twice when it sets a variable; a cd in the first reading must
        not carry into the second: there, cd src from home/src would reach home/src/src, on a
        feature branch, while the commit runs in home/src, on develop."""
        _git("init", "-q", "-b", "feature/y", str(self.tmp / "home" / "src" / "src"))
        self.assertIn("pull request", guard.reason_for("C=commit; cd src && git $C -m y"))

    @unittest.skipIf(sys.platform != "win32", "a backslash separates folders only on Windows")
    def test_windows_paths(self):
        self.assertIsNone(guard.reason_for("git -C ..\\other commit -m x"))
        self.assertIsNone(guard.reason_for("cd ..\\other && git commit -m x"))
        # bash reads ..\other as ..other: the cd fails there and ; goes on at home
        self.assertIn("pull request", guard.reason_for("cd ..\\other; git commit -m x"))
        self.assertIn("pull request", guard.reason_for("cd ..\\other-dev && git commit -m x"))

    def test_many_folder_options_do_not_overflow(self):
        self.assertIsNone(guard.reason_for("git " + "-C . " * 3000 + "status"))

# Found reviewing the guard's port (DelegateMQ #32) and its fixes (obdmind #239).
REVIEW_BLOCKED = [
    'gh repo sync owner/repo --source other/repo --force',
    'gh repo sync --force',
    'gh repo sync --forc',
    'gh pr checkout 5 --force',
    'gh pr checkout 5 -f',
    'gh pr checkout 5 -fb x',
    'gh repo sync --source other/repo -b develop',
    'gh repo sync --source=other/repo',
    'gh pr checkout 240 && git commit -am x',
    'gh pr checkout 5 -b develop',
    'gh pr checkout 5 --branch=develop',
    'gh pr checkout 5 --bra master',
    'gh pr checkout 5 -bdevelop',
    'gh pr checkout 5 -b Develop',
    'gh pr checkout 5 -db develop',
    'gh pr checkout 5 -b=develop',
    'gh pr checkout 5 -db=develop',
    'gh pr checkout 5 -b x -b develop',
    'gh pr checkout 5 -b refs/heads/develop',
    'gh pr checkout 5 -b heads/master',
    'git reset --h^ard',
    # No shared hooks folder here: any core.hooksPath skips a developer's hooks.
    'git config core.hooksPath .githooks',
    'git config set core.hooksPath .githooks',
    'git config core.hooksPath ./.githooks',
    'git config core.hooksPath .githooks/',
    'git commit -m "line 1\nline 2" --no-verify',
    'gh pr merge 60 --body "a\nb" --admin',
    'eval "git reset --hard"',
    "sudo -u root bash -c 'git push --force'",
    "find . -name x -exec bash -c 'git push --force' ;",
    'bash <<EOF\ngit push --force\nEOF',
    'git clean --f -dx',
    'git fetch -f origin x:heads/develop',
    'git push origin @{-1}',
    'gh secret -e prod delete TOKEN',
    "# Check the agent's branch\ngit push --force origin feature/x\n# it's done",
    'if bash -c "git push --force"; then echo ok; fi',
    'for r in a b; do bash -c "git push --force"; done',
    '{ bash -c "git push --force"; }',
    'winpty bash -c "git push --force"',
    'flock /tmp/l bash -c "git push --force"',
    'git fetch origin feature/y:develop',
    'git rebase --onto origin/develop base develop',
    'git rebase --root develop',
    'if /usr/bin/bash -c "git push --force"; then :; fi',
    'winpty "C:/Program Files/Git/bin/bash.exe" -c "git push --force"',
    '{ /bin/sh -c "git push --force"; }',
    'git rebase -s ort origin/develop develop',
    'git rebase --onto x --ro develop',
    'git switch develop -- && git commit -m x',
    'git checkout develop -- && git commit -m x',
    'git switch de\\velop && git commit -m x',
    'git checkout -t remotes/origin/develop && git commit -m x',
    'git rebase feature/y develop',
]
REVIEW_BLOCKED_ON_DEVELOP = [
    'git reset --soft HEAD^',
    'git reset HEAD^',
    'git reset HEAD^^',
    'git reset --keep @^',
    'git merge --ff feature/x',
    'git rebase feature/x',
    'git rebase --continue',
    'git reset --soft HEAD~1',
    'git reset HEAD~1',
    'git branch -m old-develop',
    'git update-ref HEAD HEAD~1',
    'git pull origin feature/x',
    'git pull --rebase',
    'git merge --ff-only feature/x',
    'git switch -c feature/y || git commit -m x',
    'git switch -c feature/y & git commit -m x',
    'false && git switch -c feature/y; git commit -m x',
    'if false; then git switch -c feature/y; fi; git commit -m x',
    'true || git switch -c feature/y && git commit -m x',
    'git fetch origin feature/x && git merge --ff-only FETCH_HEAD',
    'git pull fork develop',
]
REVIEW_PASSES = [
    'git reset HEAD^',
    'git reset --soft HEAD^',
    'git rebase -i HEAD^',
    'git grep -e --no-verify',
    "cat > msg.txt <<'EOF'\ncd build\nEOF\ngit commit -F msg.txt",
    'git commit -m "$(cat <<\'EOF\'\nFix it\n\nDon\'t cd build first.\nEOF\n)"',
    'git rebase origin/develop',
    'git fetch origin +refs/heads/*:refs/remotes/origin/*',
    'git branch -m feature/better-name',
    'git rebase -X theirs develop',
]
REVIEW_PASSES_ON_DEVELOP = [
    'gh repo sync',
    'gh repo sync -b develop',
    'gh repo sync --force=false',
    'gh pr checkout 5',
    'gh pr checkout 5 --force=false',
    'gh pr checkout 5 -bfix',
    'gh pr checkout 5 -b feature/y',
    'gh pr checkout 5 -Rb o/r',
    'gh pr checkout 5 -b develop-docs',
    'git reset HEAD^ -- a.py',
    'git log HEAD^',
    'git pull',
    'git pull --ff-only',
    'git pull origin develop',
    'git merge --ff-only origin/develop',
    'git merge --ff-only @{u}',
    'git merge --abort',
    'git rebase --abort',
    'git reset',
    'git reset -- a.py',
    'git reset HEAD a.py',
    'git switch -c feature/y; git commit -m x',
    'git switch -c feature/y && git commit -m x',
    'git push --tags',
    'rg src/cmd -e "git commit -m x"',
    'git pull --rebase=false origin develop',
    'git pull --no-rebase',
    'git rebase origin/develop feature/x',
    'git reset --soft HEAD',
    'git fetch origin develop:develop',
]


class ReviewFixes(GuardTest):
    def test_blocked(self):
        for command in REVIEW_BLOCKED:
            with self.subTest(command=command):
                self.assertTrue(guard.reason_for(command))

    def test_blocked_on_develop(self):
        with _on("develop"):
            for command in REVIEW_BLOCKED_ON_DEVELOP:
                with self.subTest(command=command):
                    self.assertTrue(guard.reason_for(command))

    def test_passes(self):
        for command in REVIEW_PASSES:
            with self.subTest(command=command):
                self.assertIsNone(guard.reason_for(command))

    def test_passes_on_develop(self):
        with _on("develop"):
            for command in REVIEW_PASSES_ON_DEVELOP:
                with self.subTest(command=command):
                    self.assertIsNone(guard.reason_for(command))

    def test_a_quote_that_never_closes_stays_fast(self):
        """Joining quoted lines must not rescan the text per line: agy lets a timed-out hook through.
        The split alone is timed (0.015 s now, 7 s when it was quadratic), so a slow CI machine
        cannot fail it; the whole check only has to stay well inside agy's 10 s."""
        start = time.perf_counter()
        list(guard._lines("echo '" + "\nx" * 20000))
        self.assertLess(time.perf_counter() - start, 0.5)
        start = time.perf_counter()
        guard.reason_for("echo '" + "\nx" * 20000)
        guard.reason_for("echo '\n" + "a ' b\n" * 5000 + "echo \"")
        self.assertLess(time.perf_counter() - start, 5)

    def test_a_long_line_is_refused_before_it_is_split(self):
        calls = []
        real = guard._commands
        with mock.patch.object(guard, "_commands", lambda *a: calls.append(1) or real(*a)), \
                mock.patch.object(guard, "BUDGET", 1000):
            self.assertIn("too long", guard.reason_for("echo " + "x" * 2000))
        self.assertEqual(calls, [])

    def test_no_folder_in_the_hook_event_counts_as_develop(self):
        event = {"toolCall": {"args": {"CommandLine": "git commit -m x"}}}
        with mock.patch.object(guard, "current_branch", REAL_BRANCH):
            self.assertIn("deny", self.run_hook(event, ["--agy"])[1])
        self.assertIs(guard._from_hook[0], False)       # the next check is not the hook's


class ReviewFixesRealGit(GuardTest):
    def setUp(self):
        super().setUp()
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name).resolve()

    def test_agy_reads_the_documented_folder_fields(self):
        """On develop the commit is denied; on a feature branch it passes, which shows the folder
        was read (no folder at all would count as develop and deny)."""
        for branch in ("develop", "feature/x"):
            repo = self.tmp / branch.replace("/", "-")
            _git("init", "-q", "-b", branch, str(repo))
            r, root = repo.as_posix(), self.tmp.as_posix()
            for event in ({"cwd": r, "workspacePaths": [root]},              # agy's documented fields
                          {"workspacePaths": [r]},
                          {"toolCall": {"args": {"Cwd": json.dumps(r)}}}):  # JSON-encoded
                event.setdefault("toolCall", {}).setdefault("args", {})["CommandLine"] = "git commit -m x"
                with self.subTest(branch=branch, event=event), \
                        mock.patch.object(guard, "current_branch", REAL_BRANCH):
                    denied = "deny" in self.run_hook(event, ["--agy"])[1]
                    self.assertEqual(denied, branch == "develop")

    def test_reset_of_a_file_on_develop_passes(self):
        home = self.tmp / "home"
        _git("init", "-q", "-b", "develop", str(home))
        (home / "a.cpp").write_text("x", encoding="utf-8")
        with mock.patch.object(guard, "current_branch", REAL_BRANCH), \
                mock.patch.object(guard, "_cwd", [str(home)]):
            self.assertIsNone(guard.reason_for("git reset a.cpp"))
            self.assertTrue(guard.reason_for("git reset HEAD~1"))
            # Undoing a git rm: the file is gone but staged.
            _git("add", "a.cpp", cwd=str(home))
            (home / "a.cpp").unlink()
            self.assertIsNone(guard.reason_for("git reset a.cpp"))
            self.assertTrue(guard.reason_for("git reset gone.cpp"))     # not staged: a commit


if __name__ == "__main__":
    os.chdir(ROOT)
    unittest.main()
