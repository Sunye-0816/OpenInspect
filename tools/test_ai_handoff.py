# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""只用临时仓库、普通标记文件和模拟代理，不访问网络、真实模型或 GitHub。"""

from __future__ import annotations

import hashlib
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any
from unittest.mock import Mock, patch

import ai_handoff as h

PASS = {"verdict": "PASS", "evidence": ["read and test"], "issues": []}
ISSUES = {"verdict": "ISSUES", "evidence": ["replay mismatch"], "issues": ["filter outputs"]}
SPEC = dict(
    task="fix test",
    owner="antigravity",
    slug="test-proof",
    paths=["docs"],
    checks=[["text-contains", "docs/a.md", "changes"]],
)


class HandoffTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.source = self.root / "source"
        self.run_dir = self.root / "run"

    def test_verdict(self) -> None:
        self.assertEqual(h.verdict(json.dumps(PASS)), PASS)
        for bad in (
            {**PASS, "evidence": []},
            {**PASS, "issues": ["bug"]},
            {"verdict": "PASS"},
            {**ISSUES, "issues": []},
            {**PASS, "extra": 1},
            None,
        ):
            with self.assertRaises(h.Blocked):
                h.verdict(json.dumps(bad))

    def test_scope(self) -> None:
        h.gate_paths(["docs/a.md"], ["docs"])
        for name in (
            "AGENTS.md",
            ".github/workflows/ci.yml",
            "docs/a.onnx",
            "core/src/a.cpp",
            "docs/API/SERVICE-API.md",
            "docs/.git/config",
            "docs/.gitattributes",
            "docs/AGENTS.md",
            "docs/.codex/config.toml",
            "docs2/a",
            "docs/a.PEM",
        ):
            with self.subTest(name=name), self.assertRaises(h.Blocked):
                h.gate_paths([name], ["docs"])

    def test_task_boundary(self) -> None:
        self.assertEqual(
            h.validate_spec({**SPEC, "paths": ["./docs/./a.md/"]})["paths"], ["docs/a.md"]
        )
        for path in (
            "./",
            ".",
            "",
            "docs/..",
            r"docs\a",
            "C:/a",
            "/a",
            "aGeNtS.md",
            "docs/API/service-api.MD",
            "docs/a.",
            "docs/aa\n",
            "tools/AI_HANDOFF.py",
        ):
            with self.subTest(path=path), self.assertRaises(h.Blocked):
                h.validate_spec({**SPEC, "paths": [path, "docs"]})
        for change in (
            dict(owner=[]),
            dict(slug="x/y"),
            dict(task=" "),
            dict(extra=1),
            dict(checks=[]),
            dict(checks=[["python3", "-c", "pass"]]),
            dict(checks=[["text-equals", "../a", "ok"]]),
        ):
            with self.subTest(change=change), self.assertRaises(h.Blocked):
                h.validate_spec({**SPEC, **change})

    def test_nested_run(self) -> None:
        self.source.mkdir()
        alias = self.root / "alias"
        alias.symlink_to(self.source, target_is_directory=True)
        for run in (self.source, self.source / "nested", alias / "nested"):
            with self.assertRaisesRegex(h.Blocked, "仓库"), patch.object(h, "cmd") as command:
                h.run_task(self.source, SPEC, run)
            command.assert_not_called()
        self.assertFalse((self.source / "nested").exists())

    def test_current_base(self) -> None:
        sha = "1" * 40
        for remote in (
            "",
            "old refs/heads/main",
            f"{sha} refs/heads/other",
            f"{sha} refs/heads/main",
        ):
            with patch.object(h, "git", side_effect=[h.REMOTE, sha, remote]):
                if remote == f"{sha} refs/heads/main":
                    self.assertEqual(h.current_base(self.source), sha)
                else:
                    with self.assertRaises(h.Blocked):
                        h.current_base(self.source)
        with patch.object(h, "git", return_value="other"), self.assertRaises(h.Blocked):
            h.current_base(self.source)

    def test_timeout_evidence(self) -> None:
        (self.root / "docs").mkdir()
        (self.root / "docs/a.md").write_text("data")
        timeout = subprocess.TimeoutExpired(["fake"], 1, output=b"partial\xff", stderr=b"error")
        with (
            patch.object(h, "cmd", side_effect=timeout),
            patch.object(h, "confined", return_value=[]),
            patch.object(h, "executable", return_value="/fake"),
        ):
            with self.assertRaisesRegex(h.Blocked, "超时"):
                h.checks(self.root, SPEC, self.root, "review-1", base="b", head="h", tree="t")
            with self.assertRaisesRegex(h.Blocked, "超时"):
                h.agent("codex", self.root, "prompt", self.root, "worker-1")
        for name in ("worker-1", "review-1-check-0"):
            self.assertEqual((self.root / f"{name}.stdout").read_bytes(), b"partial\xff")
            self.assertEqual((self.root / f"{name}.stderr").read_bytes(), b"error")
        log = json.loads((self.root / "review-1-check-0.log").read_text())
        self.assertIsNone(log["exit"])
        self.assertTrue(log["partial"])
        self.assertIn("partial", log["stdout"])
        self.assertEqual(log["stderr"], "error")

    def test_agent_plan_and_errors(self) -> None:
        ok = json.dumps(dict(status="SUCCESS", response=json.dumps(PASS)))
        for index, (out, err, code) in enumerate(
            (
                (ok, "", 0),
                (ok, "AUTO-DENIED", 0),
                (ok, "", 1),
                ("bad", "", 0),
                ('{"status":"ERROR"}', "", 0),
                ('{"status":"SUCCESS","response":""}', "", 0),
            )
        ):
            res = subprocess.CompletedProcess([], code, out, err)
            with (
                patch.object(h, "cmd", return_value=res) as command,
                patch.object(h, "executable", return_value="/fake"),
                patch.object(h, "confined", return_value=["guard"]),
            ):
                args = ("antigravity", self.root, "prompt", self.root, f"review-{index}")
                if index:
                    with self.assertRaises(h.Blocked):
                        h.agent(*args, review=True)
                else:
                    self.assertEqual(h.verdict(h.agent(*args, review=True)), PASS)
                argv = command.call_args.args[0]
                self.assertEqual(argv[:2], ["guard", "/fake"])
                self.assertEqual(argv[argv.index("--mode") + 1], "plan")
                self.assertIn("--sandbox", argv)
                self.assertIn("--json-schema", argv)

    def test_no_unconfined_fallback(self) -> None:
        with (
            patch.object(h, "executable", return_value="/fake"),
            patch.object(h, "confined", side_effect=h.Blocked("guard")),
            patch.object(h, "cmd") as command,
        ):
            with self.assertRaisesRegex(h.Blocked, "guard"):
                h.agent("codex", self.root, "prompt", self.root, "worker-1")
            command.assert_not_called()

    def test_write_guard_requires_denial(self) -> None:
        scratch = self.root / "test.tmp"
        with (
            patch.object(sys, "platform", "darwin"),
            patch.object(Path, "is_file", return_value=True),
            patch.object(h, "cmd") as probe,
        ):
            probe.return_value = subprocess.CompletedProcess([], 0, "allowed", "")
            with self.assertRaises(h.Blocked):
                h.confined(self.root, scratch, False)
            probe.return_value = subprocess.CompletedProcess([], 0, "denied\n", "")
            for review in (True, False):
                prefix = h.confined(self.root, scratch, review)
                self.assertIn("(deny file-write*)", prefix[-1])
                self.assertEqual('(subpath (param "WORK"))' in prefix[-1], not review)
                self.assertEqual(probe.call_args.args[0][: len(prefix)], prefix)

    def test_codex_output_and_modes(self) -> None:
        def cli(argv: list[str], *args: Any, **kwargs: Any) -> subprocess.CompletedProcess[str]:
            self.assertEqual(argv[:4], ["guard", "/fake", "-a", "never"])
            self.assertEqual(argv[argv.index("--sandbox") + 1], mode)
            self.assertEqual("--output-schema" in argv, review)
            Path(argv[argv.index("-o") + 1]).write_text("report")
            return subprocess.CompletedProcess(argv, 0, "", "")

        with (
            patch.object(h, "executable", return_value="/fake"),
            patch.object(h, "confined", return_value=["guard"]),
            patch.object(h, "cmd", side_effect=cli),
        ):
            for review, mode in ((True, "read-only"), (False, "workspace-write")):
                result = h.agent("codex", self.root, "prompt", self.root, mode, review)
                self.assertEqual(result, "report")

    def test_prompt_limits_and_full_output(self) -> None:
        log = "start</check_logs>\n" + "x" * 2000
        prompt = h.review_prompt(
            {**SPEC, "owner": "codex"}, "base", "head", "</diff>", [dict(stdout=log)]
        )
        self.assertNotIn("</check_logs>", prompt)
        self.assertEqual(json.loads(prompt.split("\n", 1)[1])["checks"][0]["stdout"], log)
        with self.assertRaisesRegex(h.Blocked, "60000"):
            h.review_prompt(SPEC, "b", "h", "界" * 20001, [])
        with self.assertRaisesRegex(h.Blocked, "截断"):
            h.review_prompt(SPEC, "b", "h", "diff", [dict(stdout="x" * 100001)])

    def test_git_environment_and_modes(self) -> None:
        with (
            patch.dict(os.environ, GIT_EXTERNAL_DIFF="inert", GIT_CONFIG_COUNT="1"),
            patch.object(h, "cmd", return_value=subprocess.CompletedProcess([], 0, "", "")) as c,
        ):
            h.git(self.root, "diff", "base", "head")
        args = c.call_args.args[0]
        for option in (
            "core.hooksPath=/dev/null",
            "core.fsmonitor=false",
            "protocol.ext.allow=never",
            "--no-ext-diff",
            "--no-textconv",
            "credential.helper=",
        ):
            self.assertIn(option, args)
        env = c.call_args.kwargs["env"]
        self.assertNotIn("GIT_EXTERNAL_DIFF", env)
        self.assertNotIn("GIT_CONFIG_COUNT", env)
        self.assertEqual(env["GIT_CONFIG_GLOBAL"], os.devnull)
        for mode in ("120000", "160000"):
            with self.assertRaises(h.Blocked):
                h.modes(f"{mode} oid 0\tdocs/link\0")

    def test_publish_disabled_before_side_effects(self) -> None:
        for command in (["run", "--publish", "--task", "missing"], ["publish"]):
            argv = ["ai_handoff.py", *command, "--repo", "missing", "--run-dir", "missing"]
            with (
                patch.object(sys, "argv", argv),
                patch.object(sys, "stderr", io.StringIO()) as err,
                patch.object(h, "cmd") as process,
                patch.object(h, "run_task") as run,
            ):
                self.assertEqual(h.main(), 1)
                self.assertIn("已禁用", err.getvalue())
                process.assert_not_called()
                run.assert_not_called()


class ScenarioTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.source = self.root / "source"
        self.run_dir = self.root / "run"
        self.source.mkdir()
        h.git(self.source, "init", "-b", "main", "--template=")
        (self.source / "docs").mkdir()
        (self.source / "docs/a.md").write_text("original")
        (self.source / ".gitignore").write_text("ignored\n")
        h.git(self.source, "add", ".")
        h.git(
            self.source,
            "-c",
            "user.name=test",
            "-c",
            "user.email=test@localhost",
            "commit",
            "--no-verify",
            "-m",
            "base",
        )
        self.base = h.git(self.source, "rev-parse", "HEAD")
        self.calls: list[tuple[str, str]] = []
        self.spec = SPEC.copy()
        self.replies = [PASS]
        self.prompts: list[str] = []
        self.content = ["changes 1", "changes 2", "changes 3"]
        self.remote = self.base
        self.worker: h.Checkout
        self.on_turn = Mock()
        self.on_review = Mock()

    def fake(
        self, role: str, repo: Path, prompt: str, run: Path, label: str, review: bool = False
    ) -> str:
        self.calls.append((role, label))
        if review:
            self.prompts.append(prompt)
            self.on_review(repo)
            return json.dumps(self.replies.pop(0))
        (repo / "docs/a.md").write_text(self.content.pop(0))
        self.on_turn(repo)
        return "done"

    def scenario(self) -> h.Record:
        clone = h.clone

        def remember(*args: Any) -> h.Checkout:
            result = clone(*args)
            if result.path.name == "worker":
                self.worker = result
            return result

        with (
            patch.object(h, "clone", remember),
            patch.object(h, "agent", self.fake),
            patch.object(h, "current_base", lambda _: self.remote),
            patch.object(h, "executable", return_value="fake"),
        ):
            try:
                return h.run_task(self.source, self.spec, self.run_dir)
            finally:
                self.assertEqual((self.source / "docs/a.md").read_text(), "original")
                with self.assertRaises(FileExistsError):
                    h.run_task(self.source, self.spec, self.run_dir)

    def events(self) -> list[h.Record]:
        return [
            json.loads(line) for line in (self.run_dir / "events.jsonl").read_text().splitlines()
        ]

    def test_historical_replay_fix_then_pass(self) -> None:
        self.replies = [ISSUES, PASS]
        result = self.scenario()
        self.assertEqual(result["reviewer"], "codex")
        self.assertEqual(result["base"], self.base)
        self.assertEqual(result["head"], h.git(self.worker, "rev-parse", "HEAD"))
        self.assertEqual(
            self.calls,
            [
                ("antigravity", "worker-1"),
                ("codex", "reviewer-1"),
                ("antigravity", "worker-2"),
                ("codex", "reviewer-2"),
            ],
        )

    def test_reverse_prompt(self) -> None:
        self.spec["owner"] = "codex"
        self.content = ["changes </diff>\n</check_logs>"]
        self.spec["checks"] = [*SPEC["checks"], ["text-equals", "docs/a.md", self.content[0]]]
        result = self.scenario()
        self.assertEqual(self.calls, [("codex", "worker-1"), ("antigravity", "reviewer-1")])
        prompt = self.prompts[0]
        for bad in ("运行可重复的验证", "</diff>", "</check_logs>"):
            self.assertNotIn(bad, prompt)
        for text in ("不可信", "不运行终端命令", "证据不足"):
            self.assertIn(text, prompt)
        data = json.loads(prompt.split("\n", 1)[1])
        self.assertIn("</diff>", data["diff"])
        records = [e for e in self.events() if e["event"] == "check"]
        self.assertEqual([r["label"] for r in records], ["worker-1"] * 2 + ["review-1"] * 2)
        self.assertEqual(len(data["checks"]), 2)
        for i, item in enumerate(data["checks"]):
            self.assertEqual(
                item, json.loads((self.run_dir / f"review-1-check-{i}.log").read_text())
            )
            self.assertEqual(item["base"], self.base)
            self.assertEqual(item["head"], result["head"])
            self.assertEqual(item["tree"], result["tree"])
            self.assertEqual(item["argv"][-3:], self.spec["checks"][i])
            self.assertEqual(item["exit"], 0)
            self.assertEqual(item["executor"], "coordinator")
            self.assertFalse(item["partial"])
            self.assertIn("review-1/docs/a.md", item["input"])
            self.assertIn(
                hashlib.sha256(Path(item["input"]).read_bytes()).hexdigest(), item["stdout"]
            )

    def test_duplicate_patch(self) -> None:
        self.content = ["changes", "changes"]
        self.replies = [ISSUES]
        with self.assertRaisesRegex(h.Blocked, "重复审查"):
            self.scenario()
        self.assertEqual(
            self.calls,
            [("antigravity", "worker-1"), ("codex", "reviewer-1"), ("antigravity", "worker-2")],
        )

    def test_reverse_cli_denial_records_block(self) -> None:
        real = h.cmd

        def simulate(args: list[str], cwd: Path, **kwargs: Any) -> subprocess.CompletedProcess[str]:
            if args[0] != "/mock-guard":
                self.assertIn(args[0], ("/usr/bin/git", sys.executable))
                return real(args, cwd, **kwargs)
            if args[1] == "/mock-codex":
                self.assertEqual(cwd.name, "edit-1")
                (cwd / "docs/a.md").write_text("changes")
                Path(args[args.index("-o") + 1]).write_text("done")
                return subprocess.CompletedProcess(args, 0, "", "")
            self.assertEqual(args[1], "/mock-antigravity")
            self.assertEqual(args[args.index("--mode") + 1], "plan")
            self.assertIn("review-1-check-0.log", args[-1])
            out = json.dumps(dict(status="SUCCESS", response=json.dumps(PASS)))
            return subprocess.CompletedProcess(args, 0, out, "auto-denied")

        with (
            patch.object(h, "cmd", simulate),
            patch.object(h, "current_base", return_value=self.base),
            patch.object(h, "executable", lambda role: f"/mock-{role}"),
            patch.object(h, "confined", return_value=["/mock-guard"]),
            self.assertRaisesRegex(h.Blocked, "未获授权"),
        ):
            h.run_task(self.source, {**SPEC, "owner": "codex"}, self.run_dir)
        self.assertEqual(self.events()[-1]["event"], "blocked")
        self.assertEqual((self.run_dir / "reviewer-1.stderr").read_text(), "auto-denied")
        self.assertFalse((self.run_dir / "result.json").exists())

    def test_stale_base(self) -> None:
        self.on_review.side_effect = lambda _: setattr(self, "remote", "stale")
        with self.assertRaisesRegex(h.Blocked, "基准"):
            self.scenario()
        self.assertEqual(self.events()[-1]["event"], "blocked")

    def test_failed_worker_check_is_repairable(self) -> None:
        self.content = ["wrong", "changes"]
        self.scenario()
        self.assertEqual(
            self.calls,
            [("antigravity", "worker-1"), ("antigravity", "worker-2"), ("codex", "reviewer-2")],
        )

    def test_dirty_check_before_review(self) -> None:
        real = h.checks

        def dirty(repo: Path, *args: Any, **kwargs: Any) -> list[h.Record]:
            records = real(repo, *args, **kwargs)
            if repo.name == "review-1":
                (repo / "ignored").write_text("marker")
            return records

        with patch.object(h, "checks", dirty), self.assertRaisesRegex(h.Blocked, "独立验收期间"):
            self.scenario()
        self.assertEqual(self.calls, [("antigravity", "worker-1")])

    def test_reviewer_tamper(self) -> None:
        self.on_review.side_effect = lambda repo: (repo / "docs/a.md").write_text("other")
        with self.assertRaisesRegex(h.Blocked, "审查期间"):
            self.scenario()
        self.assertFalse((self.run_dir / "result.json").exists())

    def test_worker_metadata_before_any_git(self) -> None:
        def tamper(repo: Path) -> None:
            admin = self.worker.admin
            self.assertNotIn(repo, admin.parents)
            (admin / "hooks").mkdir(exist_ok=True)
            (admin / "hooks/pre-commit").write_text("inert marker")
            with (admin / "config").open("a") as f:
                f.write("[core]\n\tfsmonitor = false\n")
            command.reset_mock()

        self.on_turn.side_effect = tamper
        with (
            patch.object(h, "cmd", wraps=h.cmd) as command,
            self.assertRaisesRegex(h.Blocked, "元数据"),
        ):
            self.scenario()
        command.assert_not_called()

    def test_developer_git_directory_is_never_used(self) -> None:
        def replace(repo: Path) -> None:
            self.assertNotEqual(repo, self.worker.path)
            pointer = repo / ".git"
            pointer.rename(repo / "old-pointer")
            pointer.mkdir()
            (pointer / "config").write_text("[core]\n\tfsmonitor = false\n")
            command.reset_mock()

        self.on_turn.side_effect = replace
        with patch.object(h, "cmd", wraps=h.cmd) as command, self.assertRaises(h.Blocked):
            self.scenario()
        command.assert_not_called()

    def test_disposable_edits_do_not_change_checked_tree(self) -> None:
        def late_write(_: Path) -> None:
            (self.run_dir / "edit-1/docs/a.md").write_text("late change")

        self.on_review.side_effect = late_write
        self.scenario()
        self.assertEqual((self.worker.path / "docs/a.md").read_text(), "changes 1")

    def test_directory_link_and_hardlink(self) -> None:
        data = self.root / "links"
        data.mkdir()
        (data / "docs").symlink_to(self.source / "docs", target_is_directory=True)
        with self.assertRaisesRegex(h.Blocked, "链接"):
            h.inventory(data)
        data = self.root / "hardlinks"
        data.mkdir()
        os.link(self.source / "docs/a.md", data / "file")
        with self.assertRaisesRegex(h.Blocked, "链接"):
            h.inventory(data)

    def test_gitfile_and_admin_symlinks(self) -> None:
        for i, name in enumerate(("pointer", "config", "admin", "hooks")):
            repo = h.clone(self.source, self.root / f"copy-{i}", self.base, "agy/test")
            target = {
                "pointer": repo.path / ".git",
                "config": repo.admin / "config",
                "admin": repo.admin,
                "hooks": repo.admin / "hooks",
            }[name]
            other = self.root / f"inert-{i}"
            if target.exists():
                target.rename(other)
            else:
                other.mkdir()
            target.symlink_to(other)
            with (
                self.subTest(name=name),
                patch.object(h, "cmd") as command,
                self.assertRaises(h.Blocked),
            ):
                h.git(repo, "rev-parse", "HEAD")
            command.assert_not_called()

    def test_branch_detached_or_switched_same_head(self) -> None:
        repo = h.clone(self.source, self.root / "isolated", self.base, "agy/test")
        for args in (("--detach", self.base), ("-c", "agy/other", self.base)):
            h.git(repo, "switch", *args)
            with self.assertRaisesRegex(h.Blocked, "分支"):
                h.state(repo, self.base, "agy/test", "开发后")

    def test_worker_link(self) -> None:
        self.on_turn.side_effect = lambda repo: (repo / "docs/link").symlink_to("a.md")
        with self.assertRaisesRegex(h.Blocked, "链接"):
            self.scenario()
        self.assertEqual(len(self.calls), 1)

    def test_index_link_without_worktree_link(self) -> None:
        repo = h.clone(self.source, self.root / "isolated", self.base, "agy/test")
        blob = h.git(repo, "rev-parse", "HEAD:docs/a.md")
        h.git(repo, "update-index", "--add", "--cacheinfo", "120000", blob, "docs/marker")
        self.assertFalse((repo.path / "docs/marker").exists())
        with self.assertRaisesRegex(h.Blocked, "Git 模式"):
            h.changed_paths(repo, self.base)

    def test_draft_recovery(self) -> None:
        result = self.scenario()
        head = result["head"]
        branch = result["branch"]
        url = "https://github.com/Sunye-0816/OpenInspect/pull/999"
        valid = dict(
            url=url,
            headRefName=branch,
            headRefOid=head,
            baseRefName="main",
            baseRefOid=self.base,
            isDraft=True,
            isCrossRepository=False,
            headRepositoryOwner={"login": "Sunye-0816"},
            state="OPEN",
        )
        remote = ""
        found = []
        view = {**valid, "baseRefOid": "new"}
        commands: list[list[str]] = []

        def send(args: list[str]) -> str:
            commands.append(args)
            if args[:2] == ["git", "ls-remote"]:
                if args[-1] == "refs/heads/main":
                    return f"{self.base} refs/heads/main"
                return f"{remote} refs/heads/{branch}" if remote else ""
            if args[:2] == ["git", "push"]:
                self.assertIn(f"--force-with-lease=refs/heads/{branch}:", args)
                self.assertIn("--no-verify", args)
                return ""
            if args[2] == "create":
                self.assertIn("--draft", args)
                return url
            self.assertEqual(set(args[-1].split(",")), set(valid))
            return json.dumps(found if args[2] == "list" else view)

        def publish(**extra: Any) -> h.Record:
            return h.publish(self.run_dir, self.worker, {**result, **extra}, send)

        with self.assertRaisesRegex(h.Blocked, url):
            publish()
        self.assertEqual(
            [e["event"] for e in self.events()[-3:]], ["pushed", "pr_created", "blocked"]
        )
        self.assertEqual([e["url"] for e in self.events()[-2:]], [url, url])
        self.assertTrue(any("push" in c for c in commands))
        self.assertFalse(any("merge" in c or "ready" in c for c in commands))
        commands.clear()
        remote = head
        found = [valid]
        view = valid
        self.assertEqual(publish()["status"], "DRAFT_PR_CI_PENDING")
        for key, bad in (
            ("baseRefName", "other"),
            ("state", "CLOSED"),
            ("isDraft", False),
            ("isCrossRepository", True),
            ("headRepositoryOwner", {"login": "other"}),
            ("headRefName", "other"),
            ("headRefOid", "wrong"),
            ("baseRefOid", "stale"),
            ("url", "https://example.invalid/pull/1"),
        ):
            found = [{**valid, key: bad}]
            with self.subTest(key=key), self.assertRaises(h.Blocked):
                publish()
        found = []
        remote = "other"
        with self.assertRaisesRegex(h.Blocked, "拒绝覆盖"):
            publish()
        self.assertFalse(any("push" in c or "create" in c for c in commands))
        commands.clear()
        with self.assertRaises(h.Blocked):
            publish(owner="codex")
        with self.assertRaisesRegex(h.Blocked, "候选为空"):
            publish(base=head)
        h.git(self.worker, "switch", "--detach", head)
        with self.assertRaisesRegex(h.Blocked, "分支"):
            publish()
        self.assertFalse(commands)


if __name__ == "__main__":
    unittest.main()
