# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""双 AI 单任务调度器。默认本地运行；不合并、不修改共享工作树。"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROLES = {"codex": "antigravity", "antigravity": "codex"}
BRANCH_PREFIX = {"codex": "codex", "antigravity": "agy"}
PROTECTED = (
    ".github/",
    "AGENTS.md",
    "CLAUDE.md",
    "GEMINI.md",
    "core/include/oi/",
    "core/src/license_policy.cpp",
    "third_party/",
    "python/oi_tools/model_meta.py",
    "CMakeLists.txt",
    "vcpkg.json",
    "cmake/",
    "docs/api/service-api.md",
    "ui/package.json",
    "ui/package-lock.json",
    "ui/.npmrc",
    "tools/check_licenses.py",
    "tools/ai_handoff.py",
    "tools/test_ai_handoff.py",
)
SCHEMA = {
    "type": "object",
    "properties": {
        "verdict": {"type": "string", "enum": ["PASS", "ISSUES", "BLOCKED"]},
        "evidence": {"type": "array", "items": {"type": "string"}},
        "issues": {"type": "array", "items": {"type": "string"}},
    },
    "required": ["verdict", "evidence", "issues"],
    "additionalProperties": False,
}


class Blocked(RuntimeError):
    pass


def cmd(args, cwd, timeout=180, check=True):
    result = subprocess.run(
        args,
        cwd=cwd,
        capture_output=True,
        text=True,
        timeout=timeout,
        stdin=subprocess.DEVNULL,
    )
    if check and result.returncode:
        raise Blocked(f"{args[0]} 返回 {result.returncode}: {result.stderr[-1200:]}")
    return result


def git(cwd, *args):
    return cmd(["git", *args], cwd).stdout.strip()


def match(path, prefix):
    return path == prefix or path.startswith(prefix.rstrip("/") + "/")


def changed_paths(repo, base):
    # 包括未跟踪文件、未提交改动和已提交改动。
    result = cmd(["git", "diff", "--no-renames", "--name-only", "-z", base, "--"], repo).stdout
    extra = cmd(["git", "ls-files", "--others", "--exclude-standard", "-z"], repo).stdout
    return sorted(set((result + extra).strip("\x00").split("\x00")) - {""})


def gate_paths(paths, allowed):
    for path in paths:
        if any(match(path, p) for p in PROTECTED):
            raise Blocked(f"需单独审批的契约或调度器文件: {path}")
        if not any(match(path, p) for p in allowed):
            raise Blocked(f"超出任务范围: {path}")
        if re.search(r"\.(onnx|pt|pth|engine|pem|key|p12|pfx)$", path, re.I):
            raise Blocked(f"不允许自动提交模型或密钥: {path}")


def validate_spec(spec):
    if not isinstance(spec, dict) or set(spec) != {"task", "owner", "slug", "paths", "checks"}:
        raise Blocked("任务 JSON 必须包含且仅包含 task, owner, slug, paths, checks。")
    if spec["owner"] not in ROLES or not re.fullmatch(r"[a-z0-9][a-z0-9-]{0,59}", spec["slug"]):
        raise Blocked("负责人或分支短名不合法。")
    if not isinstance(spec["task"], str) or not spec["task"].strip():
        raise Blocked("任务内容为空。")
    if not isinstance(spec["paths"], list) or not spec["paths"]:
        raise Blocked("必须列明允许修改的路径。")
    for path in spec["paths"]:
        if (
            not isinstance(path, str)
            or not path
            or Path(path).is_absolute()
            or ".." in Path(path).parts
            or path in {".", "/"}
        ):
            raise Blocked("不允许绝对路径、父目录或整个仓库作为修改范围。")
    if not isinstance(spec["checks"], list) or not spec["checks"]:
        raise Blocked("必须给出至少一条可独立重跑的验收命令。")
    for argv in spec["checks"]:
        if (
            not isinstance(argv, list)
            or not argv
            or not all(isinstance(a, str) and a for a in argv)
        ):
            raise Blocked("验收命令必须是参数数组，不得使用 shell 字符串。")
    return spec


def executable(role):
    if role == "codex":
        return shutil.which("codex")
    return shutil.which("agy") or (
        str(Path.home() / ".local/bin/agy") if (Path.home() / ".local/bin/agy").is_file() else None
    )


def ledger(path, event, **details):
    with (path / "events.jsonl").open("a", encoding="utf-8") as file:
        file.write(json.dumps({"event": event, **details}, ensure_ascii=False) + "\n")
        file.flush()
        os.fsync(file.fileno())


def agent(role, repo, prompt, run, label, review=False):
    program = executable(role)
    if not program:
        raise Blocked(f"{role} CLI 未安装")
    schema = run / "review-schema.json"
    schema.write_text(json.dumps(SCHEMA), encoding="utf-8")
    if role == "codex":
        final = run / f"{label}.final"
        args = [
            program,
            "-a",
            "never",
            "exec",
            "--sandbox",
            "read-only" if review else "workspace-write",
            "--ephemeral",
            "--color",
            "never",
            "-o",
            str(final),
        ]
        if review:
            args += ["--output-schema", str(schema)]
        args += [prompt]
    else:
        args = [
            program,
            "--no-server",
            "--sandbox",
            "--mode",
            "plan" if review else "auto",
            "--print-timeout",
            "20m",
            "--output-format",
            "json",
        ]
        if review:
            args += ["--json-schema", str(schema)]
        args += ["-p", prompt]
    ledger(run, "agent_start", role=role, label=label, head=git(repo, "rev-parse", "HEAD"))
    result = cmd(args, repo, timeout=1250, check=False)
    (run / f"{label}.stdout").write_text(result.stdout, encoding="utf-8")
    (run / f"{label}.stderr").write_text(result.stderr, encoding="utf-8")
    if result.returncode:
        raise Blocked(f"{role} {label} 失败，退出码 {result.returncode}；查看该轮日志。")
    if role == "antigravity":
        try:
            output = json.loads(result.stdout)
            if output["status"] != "SUCCESS":
                raise Blocked(f"Antigravity 状态为 {output['status']}")
            response = output["response"]
        except (KeyError, ValueError, TypeError) as exc:
            raise Blocked("Antigravity 返回内容不符合预期") from exc
    else:
        if not final.is_file():
            raise Blocked("Codex 没有完整的最终报告")
        response = final.read_text(encoding="utf-8")
    ledger(run, "agent_end", role=role, label=label)
    return response


def checks(repo, spec, run, label):
    for index, argv in enumerate(spec["checks"]):
        result = cmd(argv, repo, timeout=1200, check=False)
        log = f"{label}-check-{index}.log"
        (run / log).write_text(result.stdout + "\n" + result.stderr, encoding="utf-8")
        ledger(run, "check", label=label, argv=argv, exit=result.returncode, log=log)
        if result.returncode:
            return (
                f"验收命令 {argv!r} 失败，日志 {log}: {result.stdout[-700:]} {result.stderr[-700:]}"
            )
    return ""


def verdict(response):
    try:
        data = json.loads(response)
    except (TypeError, ValueError) as exc:
        raise Blocked("审查结果不是合法 JSON") from exc
    if not isinstance(data, dict) or set(data) != set(SCHEMA["required"]):
        raise Blocked("审查报告字段不完整")
    if data["verdict"] not in ("PASS", "ISSUES", "BLOCKED"):
        raise Blocked("审查报告结论不合法")
    for key in ("evidence", "issues"):
        if not isinstance(data[key], list) or not all(
            isinstance(v, str) and v.strip() for v in data[key]
        ):
            raise Blocked("审查报告证据格式不合法")
    if data["verdict"] == "PASS" and (not data["evidence"] or data["issues"]):
        raise Blocked("PASS 必须有证据且不能有阻塞问题")
    if data["verdict"] == "ISSUES" and not data["issues"]:
        raise Blocked("ISSUES 缺少具体问题")
    return data


def current_base(source):
    local = git(source, "rev-parse", "refs/remotes/origin/main")
    remote = git(source, "ls-remote", "origin", "refs/heads/main").split()
    if not remote or remote[0] != local:
        raise Blocked("origin/main 与远程不一致，请先更新源仓库的远程引用。")
    return local


def run_task(source, spec, run):
    validate_spec(spec)
    for role in ROLES:
        if not executable(role):
            raise Blocked(f"{role} CLI 缺失")
    # 每次启动都是显式任务授权，拒绝重复使用已有运行目录。
    run.mkdir(parents=True, exist_ok=False, mode=0o700)
    try:
        base = current_base(source)
        branch = f"{BRANCH_PREFIX[spec['owner']]}/{spec['slug']}"
        owner, reviewer = spec["owner"], ROLES[spec["owner"]]
        (run / "task.json").write_text(
            json.dumps(spec, ensure_ascii=False, indent=2), encoding="utf-8"
        )
        ledger(run, "start", base=base, branch=branch, owner=owner, reviewer=reviewer)
        worker = run / "worker"
        git(source, "clone", "--no-hardlinks", "--local", str(source), str(worker))
        git(worker, "remote", "remove", "origin")
        git(worker, "switch", "-c", branch, base)
        brief = (
            "这是用户批准的 OpenInspect 双 AI 单任务试点；仅限此独立克隆。"
            "先读 AGENTS.md。不得推送、合并、改契约文件、下载模型或访问真实相机/PLC/MES，"
            "不得编辑其他工作树。调度器负责提交，不要自己提交。"
            f"任务：{spec['task']}\n允许路径：{spec['paths']}\n验收命令：{spec['checks']}\n"
            "报告完成情况以及无法验证的内容。"
        )
        feedback = ""
        visited = set()
        for attempt in range(1, 4):
            before = git(worker, "rev-parse", "HEAD")
            agent(owner, worker, brief + "\n上一轮反馈：" + feedback, run, f"worker-{attempt}")
            if git(worker, "rev-parse", "HEAD") != before:
                raise Blocked("开发 AI 自行提交或切换了 HEAD，停止自动流程")
            gate_paths(changed_paths(worker, base), spec["paths"])
            if not changed_paths(worker, base):
                raise Blocked("开发者未产生可验证改动")
            failure = checks(worker, spec, run, f"worker-{attempt}")
            gate_paths(changed_paths(worker, base), spec["paths"])
            if failure:
                feedback = failure
                continue
            git(worker, "add", "-A")
            if not git(worker, "diff", "--cached", "--name-only"):
                raise Blocked("未产生新补丁；拒绝重复审查")
            git(
                worker,
                "-c",
                "user.name=OpenInspect Handoff",
                "-c",
                "user.email=handoff@localhost",
                "commit",
                "-m",
                f"test(handoff): {spec['slug']} round {attempt}",
            )
            head = git(worker, "rev-parse", "HEAD")
            patch = git(worker, "diff", base, head)
            if patch in visited:
                raise Blocked("相同补丁已审查过；停止重复消耗额度")
            visited.add(patch)
            if git(worker, "status", "--porcelain"):
                raise Blocked("开发工作树仍有未提交改动")
            if current_base(source) != base:
                raise Blocked("本地 origin/main 已更新；旧基准不可沿用")
            review = run / f"review-{attempt}"
            git(worker, "clone", "--no-hardlinks", "--local", str(worker), str(review))
            git(review, "remote", "remove", "origin")
            git(review, "switch", "--detach", head)
            # 独立克隆重跑验收，不能使用开发者的构建目录。
            failure = checks(review, spec, run, f"review-{attempt}")
            if failure:
                feedback = failure
                ledger(run, "review_checks_failed", head=head, base=base)
                continue
            prompt = (
                f"你是独立审查者 {reviewer}，不是开发者 {owner}。"
                f"只读审查准确提交 {head} 相对基准 {base} 的差异和实际行为。"
                "不可修改、提交、推送、合并、接触生产设备或读取无关数据。"
                "运行可重复的验证；测试未覆盖、无法验证或证据不够时 BLOCKED。"
                "仅有 CI/编译通过不能证明功能正确。报告 JSON，字段 verdict（PASS/ISSUES/BLOCKED）、"
                "evidence（具体命令及结果）、issues（阻塞问题）。"
                f"任务：{spec['task']}\n验收命令：{spec['checks']}\n"
                "调度器已在此独立克隆重跑指定验收命令并通过。请检查其覆盖范围和结果，"
                "如需额外验证但只读模式不允许，报告 BLOCKED。\n"
            )
            response = agent(reviewer, review, prompt, run, f"reviewer-{attempt}", review=True)
            if git(review, "rev-parse", "HEAD") != head or git(review, "status", "--porcelain"):
                raise Blocked("审查工作树被修改，该审查无效")
            if (
                git(worker, "rev-parse", "HEAD") != head
                or git(worker, "status", "--porcelain")
                or current_base(source) != base
            ):
                raise Blocked("审查期间提交或基准变化，该审查无效")
            data = verdict(response)
            ledger(run, "review", base=base, head=head, reviewer=reviewer, **data)
            if data["verdict"] == "BLOCKED":
                raise Blocked("独立审查未完成：" + str(data["issues"]))
            if data["verdict"] == "ISSUES":
                feedback = "\n".join(data["issues"])
                continue
            result = {
                "status": "LOCAL_CANDIDATE",
                "head": head,
                "base": base,
                "branch": branch,
                "owner": owner,
                "reviewer": reviewer,
                "review": data,
                "worktree": str(worker),
            }
            (run / "result.json").write_text(
                json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8"
            )
            ledger(run, "candidate", head=head, base=base)
            return result
        raise Blocked("已达到三轮上限，未取得独立审查通过")
    except (Blocked, subprocess.TimeoutExpired, OSError) as exc:
        ledger(run, "blocked", reason=str(exc))
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("doctor")
    run = sub.add_parser("run")
    run.add_argument("--repo", type=Path, required=True)
    run.add_argument("--task", type=Path, required=True)
    run.add_argument("--run-dir", type=Path, required=True)
    args = parser.parse_args()
    if args.command == "doctor":
        found = {role: executable(role) for role in ROLES}
        print(json.dumps(found, indent=2))
        return 0 if all(found.values()) else 1
    try:
        spec = json.loads(args.task.read_text(encoding="utf-8"))
        result = run_task(args.repo.resolve(), spec, args.run_dir.resolve())
        print(json.dumps(result, ensure_ascii=False, indent=2))
        return 0
    except (Blocked, subprocess.TimeoutExpired, OSError, ValueError, TypeError) as exc:
        print(f"BLOCKED: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
