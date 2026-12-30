# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""双 AI 调度单元测试：使用隔离 Git 仓库和模拟执行器，不消耗 AI 额度。"""

import json
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import ai_handoff as h


class HandoffTests(unittest.TestCase):
    def test_verdict(self):
        good = {"verdict": "PASS", "evidence": ["read and test"], "issues": []}
        self.assertEqual(h.verdict(json.dumps(good)), good)
        for bad in ({**good, "evidence": []}, {**good, "issues": ["bug"]}, {"verdict": "PASS"}):
            with self.assertRaises(h.Blocked):
                h.verdict(json.dumps(bad))

    def test_scope(self):
        h.gate_paths(["docs/a.md"], ["docs"])
        for bad in ("AGENTS.md", ".github/workflows/ci.yml", "docs/a.onnx", "core/src/a.cpp"):
            with self.assertRaises(h.Blocked):
                h.gate_paths([bad], ["docs"])

    def scenario(self, replies, stale=False, unchanged=False):
        spec = {
            "task": "fix test",
            "owner": "antigravity",
            "slug": "test-proof",
            "paths": ["docs"],
            "checks": [["python3", "-c", "assert True"]],
        }
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "source"
            source.mkdir()
            h.git(source, "init", "-b", "main")
            (source / "docs").mkdir()
            (source / "docs/a.md").write_text("original")
            h.git(source, "add", ".")
            h.git(
                source,
                "-c",
                "user.name=test",
                "-c",
                "user.email=test@localhost",
                "commit",
                "-m",
                "base",
            )
            base = h.git(source, "rev-parse", "HEAD")
            run = root / "run"
            calls = []

            def fake(role, repo, prompt, run, label, review=False):
                calls.append((role, label))
                if review:
                    value = replies.pop(0)
                    if stale:
                        bases[0] = "new-head"
                    return json.dumps(value)
                (repo / "docs/a.md").write_text("changes" if unchanged else label)
                return "done"

            bases = [base]
            with (
                patch.object(h, "agent", fake),
                patch.object(h, "current_base", lambda _: bases[0]),
                patch.object(h, "executable", lambda _: "fake"),
            ):
                if stale or unchanged:
                    with self.assertRaises(h.Blocked):
                        h.run_task(source, spec, run)
                else:
                    result = h.run_task(source, spec, run)
                    self.assertEqual(result["reviewer"], "codex")
                    self.assertEqual(result["base"], base)
                    self.assertEqual(
                        result["head"], h.git(Path(result["worktree"]), "rev-parse", "HEAD")
                    )
                with self.assertRaises(FileExistsError):
                    h.run_task(source, spec, run)
            self.assertEqual((source / "docs/a.md").read_text(), "original")
            return calls

    def test_historical_replay_fix_then_pass(self):
        issues = {
            "verdict": "ISSUES",
            "evidence": ["replay mismatch"],
            "issues": ["filter outputs"],
        }
        good = {
            "verdict": "PASS",
            "evidence": ["regression fails before, passes after"],
            "issues": [],
        }
        self.assertEqual(
            self.scenario([issues, good]),
            [
                ("antigravity", "worker-1"),
                ("codex", "reviewer-1"),
                ("antigravity", "worker-2"),
                ("codex", "reviewer-2"),
            ],
        )

    def test_stale_base(self):
        good = {"verdict": "PASS", "evidence": ["test"], "issues": []}
        self.scenario([good], stale=True)

    def test_duplicate_patch(self):
        issues = {"verdict": "ISSUES", "evidence": ["test"], "issues": ["fix"]}
        self.assertEqual(
            self.scenario([issues], unchanged=True),
            [("antigravity", "worker-1"), ("codex", "reviewer-1"), ("antigravity", "worker-2")],
        )

    def test_publish_without_overwrite_or_merge(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            spec = {
                "task": "test",
                "owner": "antigravity",
                "slug": "publish-test",
                "paths": ["docs"],
                "checks": [["python3", "-c", "assert True"]],
            }
            (root / "task.json").write_text(json.dumps(spec))
            result = {
                "status": "LOCAL_CANDIDATE",
                "head": "head",
                "base": "base",
                "branch": "agy/publish-test",
                "owner": "antigravity",
                "reviewer": "codex",
                "review": {"verdict": "PASS", "evidence": ["test"], "issues": []},
            }
            git_calls = []
            cli_calls = []
            remote_head = [""]
            url = "https://github.com/Sunye-0816/OpenInspect/pull/999"
            snapshot = {
                "url": url,
                "headRefOid": "head",
                "baseRefOid": "base",
                "state": "OPEN",
                "isDraft": True,
            }

            def fake_git(repo, *args):
                git_calls.append(args)
                if args[0] == "remote":
                    return "https://github.com/Sunye-0816/OpenInspect.git"
                if args[0] == "rev-parse":
                    return "head"
                if args[0] == "ls-remote":
                    return remote_head[0]
                return ""

            def fake_cmd(args, cwd, **kwargs):
                cli_calls.append(args)
                if args[1:3] == ["pr", "list"]:
                    return SimpleNamespace(stdout=json.dumps([]))
                if args[1:3] == ["pr", "create"]:
                    return SimpleNamespace(stdout=url)
                if args[1:3] == ["pr", "view"]:
                    return SimpleNamespace(stdout=json.dumps(snapshot))
                return SimpleNamespace(stdout="")

            with (
                patch.object(h, "github_cli", lambda: "gh"),
                patch.object(h, "git", fake_git),
                patch.object(h, "cmd", fake_cmd),
                patch.object(h, "current_base", lambda _: "base"),
                patch.object(h, "changed_paths", lambda *_: ["docs/a.md"]),
            ):
                published = h.publish(root, root, result)
                self.assertEqual(published["status"], "DRAFT_PR_CI_PENDING")
                self.assertTrue(any(a[0] == "push" for a in git_calls))
                self.assertTrue(any("--draft" in a for a in cli_calls))
                self.assertFalse(any("merge" in a or "ready" in a for a in cli_calls))
                remote_head[0] = "different refs/heads/agy/publish-test"
                git_calls.clear()
                with self.assertRaises(h.Blocked):
                    h.publish(root, root, result)
                self.assertFalse(any(a[0] == "push" for a in git_calls))


if __name__ == "__main__":
    unittest.main()
