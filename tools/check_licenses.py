#!/usr/bin/env python3
# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""OpenInspect 的许可证检查。每次提 PR 前运行；CI 在每次推送时也会运行。

检查内容：
  1. core/src/license_policy.cpp 与 third_party/license_policy.json 一致。
  2. third_party/dependencies.json 中每个 approved 条目的许可证都被允许
     （LGPL 只能 use=link-dynamic；仅限工具链的许可证只能 use=tooling-only）。
  3. vcpkg.json 和 python/pyproject.toml 中的每个依赖都已在登记表中 approved。
  4. 界面的 ui/package.json 中的每个直接依赖都已在登记表中 approved（dependencies 随产品发布，
     不能登记成 tooling-only）；ui/package-lock.json 中的每个包（含间接依赖）都写了许可证，
     而且在白名单里。
  5. 代码里没有出现被禁用的包或代码片段。
  6. 每个源文件都带有 SPDX-License-Identifier 文件头。

用法：python3 tools/check_licenses.py [--notices 输出文件]
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

try:
    import tomllib  # Python 3.11+
except ModuleNotFoundError:  # pragma: no cover
    tomllib = None

ROOT = Path(__file__).resolve().parent.parent
SOURCE_DIRS = ["core", "plugins", "apps", "tests", "python", "tools", "ui"]
SOURCE_EXTS = {".h", ".hpp", ".cpp", ".cc", ".py", ".ts", ".tsx", ".css"}
DEPS_FILE = "third_party/dependencies.json"
UI_PACKAGE = "ui/package.json"
UI_LOCK = "ui/package-lock.json"
SKIP_PARTS = {"third_party", "build", "__pycache__", ".venv", "node_modules", "dist",
              "test-results", "playwright-report"}

errors: list[str] = []


def err(msg: str) -> None:
    errors.append(msg)


def norm(name: str) -> str:
    return re.split(r"[\s(\[<>=!~;]", name.strip().lower(), maxsplit=1)[0].replace("_", "-")


def evaluate(expr: str, policy: dict) -> str:
    """Return 'allowed', 'dynamic_only', 'tooling_only' or 'denied' for a flat SPDX expression."""
    allowed = set(policy["allowed"])
    dyn = set(policy["dynamic_only"])
    tool = set(policy["tooling_only"])

    def one(i: str) -> str:
        i = i.strip(" ()")
        if i in allowed:
            return "allowed"
        if i in dyn:
            return "dynamic_only"
        if i in tool:
            return "tooling_only"
        return "denied"

    rank = {"allowed": 0, "dynamic_only": 1, "tooling_only": 2, "denied": 3}
    if " OR " in expr:
        return min((one(p) for p in expr.split(" OR ")), key=rank.get)
    return max((one(p) for p in expr.split(" AND ")), key=rank.get)


def check_cpp_mirror(policy: dict) -> None:
    src = (ROOT / "core/src/license_policy.cpp").read_text(encoding="utf-8")
    for tag, key in (("ALLOWED", "allowed"), ("DYNAMIC-ONLY", "dynamic_only")):
        m = re.search(rf"BEGIN-{tag}(.*?)END-{tag}", src, re.S)
        found = set(re.findall(r'"([^"]+)"', m.group(1))) if m else set()
        want = set(policy[key])
        if found != want:
            err(f"license_policy.cpp {key} list differs from license_policy.json: "
                f"cpp-only={sorted(found - want)} json-only={sorted(want - found)}")


def check_dependencies(policy: dict, deps: list[dict]) -> None:
    for d in deps:
        if d.get("status") != "approved":
            continue
        verdict = evaluate(d["license"], policy)
        if verdict == "denied":
            err(f"dependency '{d['name']}' is approved but license '{d['license']}' is not allowed")
        elif verdict == "dynamic_only" and d.get("use") != "link-dynamic":
            err(f"dependency '{d['name']}' ({d['license']}) must use link-dynamic, "
                f"not {d.get('use')}")
        elif verdict == "tooling_only" and d.get("use") != "tooling-only":
            err(f"dependency '{d['name']}' ({d['license']}) may only be used as tooling-only")


def approved_names(deps: list[dict]) -> set[str]:
    out = set()
    for d in deps:
        if d.get("status") == "approved":
            out.add(norm(d["name"]))
    return out


def check_manifests(policy: dict, deps: list[dict]) -> None:
    approved = approved_names(deps)
    banned = {norm(p) for p in policy["banned_python_packages"]}

    vcpkg = json.loads((ROOT / "vcpkg.json").read_text(encoding="utf-8"))
    names = [x if isinstance(x, str) else x["name"] for x in vcpkg.get("dependencies", [])]
    for feat in vcpkg.get("features", {}).values():
        names += [x if isinstance(x, str) else x["name"] for x in feat.get("dependencies", [])]
    for n in names:
        if norm(n) not in approved:
            err(f"vcpkg.json depends on '{n}', which is not approved in {DEPS_FILE}")

    pyproject = ROOT / "python/pyproject.toml"
    if pyproject.exists() and tomllib is not None:
        data = tomllib.loads(pyproject.read_text(encoding="utf-8"))
        proj = data.get("project", {})
        reqs = list(proj.get("dependencies", []))
        for extra in proj.get("optional-dependencies", {}).values():
            reqs += extra
        for r in reqs:
            n = norm(r)
            if n in banned:
                err(f"python/pyproject.toml requires banned package '{n}'")
            elif n not in approved and n not in PY_DEV_TOOLS:
                err(f"python/pyproject.toml requires '{n}', which is not approved in {DEPS_FILE}")


# 只在开发时使用、不随产品发布的工具（测试框架、代码检查）。
PY_DEV_TOOLS = {"pytest", "ruff"}


def check_npm(policy: dict, deps: list[dict]) -> None:
    """界面的 npm 依赖。直接依赖照 vcpkg.json 的规矩要先登记；间接依赖很多（大多是各平台的
    二进制包），不逐个登记，改为按锁文件里 npm 记下的许可证逐个检查。"""
    pkg_path = ROOT / UI_PACKAGE
    if not pkg_path.exists():
        return
    pkg = json.loads(pkg_path.read_text(encoding="utf-8"))
    registered = {norm(d["name"]): d for d in deps if d.get("status") == "approved"}
    for section in ("dependencies", "devDependencies"):
        for name in pkg.get(section, {}):
            d = registered.get(norm(name))
            if d is None:
                err(f"{UI_PACKAGE} {section} has '{name}', which is not approved in {DEPS_FILE}")
            elif section == "dependencies" and d.get("use") in ("tooling-only", "training-only"):
                err(f"{UI_PACKAGE} ships '{name}' in the UI, but {DEPS_FILE} registers it as "
                    f"{d.get('use')}")

    lock_path = ROOT / UI_LOCK
    if not lock_path.exists():
        err(f"{UI_LOCK} is missing: run npm install in ui/ and commit the lockfile")
        return
    lock = json.loads(lock_path.read_text(encoding="utf-8"))
    for path, info in sorted(lock.get("packages", {}).items()):
        if not path:  # 根项目自己
            continue
        name = path.rsplit("node_modules/", 1)[-1]
        lic = info.get("license")
        if not isinstance(lic, str) or not lic.strip():
            err(f"{UI_LOCK}: package '{name}' {info.get('version', '')} has no license field")
        elif evaluate(lic.strip(), policy) != "allowed":
            err(f"{UI_LOCK}: package '{name}' {info.get('version', '')} has license '{lic}', "
                "which is not allowed")


def iter_sources():
    for d in SOURCE_DIRS:
        base = ROOT / d
        if not base.exists():
            continue
        for p in base.rglob("*"):
            skipped = SKIP_PARTS & set(p.relative_to(ROOT).parts)
            if p.is_file() and p.suffix in SOURCE_EXTS and not skipped:
                yield p


def check_sources(policy: dict) -> None:
    patterns = policy["banned_source_patterns"]
    self_path = Path(__file__).resolve()
    for p in iter_sources():
        text = p.read_text(encoding="utf-8", errors="replace")
        rel = p.relative_to(ROOT)
        if "SPDX-License-Identifier:" not in "\n".join(text.splitlines()[:5]):
            err(f"{rel}: missing SPDX-License-Identifier header in the first 5 lines")
        if p.resolve() == self_path:
            continue
        for pat in patterns:
            if pat in text:
                err(f"{rel}: contains banned pattern '{pat}'")


def write_notices(deps: list[dict], out: Path) -> None:
    lines = ["OpenInspect third-party notices", "=" * 32, ""]
    for d in sorted(deps, key=lambda x: x["name"].lower()):
        if d.get("status") == "approved" and d.get("use") not in ("training-only", "tooling-only"):
            lines.append(f"{d['name']}  [{d['license']}]  {d.get('url', '')}")
    out.write_text("\n".join(lines) + "\n", encoding="utf-8")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--notices", type=Path,
                    help="write THIRD_PARTY_NOTICES.txt for shipped components")
    args = ap.parse_args()

    policy = json.loads((ROOT / "third_party/license_policy.json").read_text(encoding="utf-8"))
    deps = json.loads((ROOT / DEPS_FILE).read_text(encoding="utf-8"))["dependencies"]

    check_cpp_mirror(policy)
    check_dependencies(policy, deps)
    check_manifests(policy, deps)
    check_npm(policy, deps)
    check_sources(policy)
    if args.notices:
        write_notices(deps, args.notices)

    if errors:
        print("License check FAILED:")
        for e in errors:
            print("  - " + e)
        return 1
    print("License check passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
