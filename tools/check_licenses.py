#!/usr/bin/env python3
# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""License gate for OpenInspect. Run before every PR; CI runs it on every push.

Checks:
  1. core/src/license_policy.cpp matches third_party/license_policy.json.
  2. Every approved entry in third_party/dependencies.json has an allowed license
     (LGPL only with use=link-dynamic; tooling-only licenses only with use=tooling-only).
  3. Every vcpkg.json dependency and every python/pyproject.toml dependency is approved there.
  4. No banned package or source pattern appears in the tree.
  5. Every source file carries an SPDX-License-Identifier header.

Usage:  python3 tools/check_licenses.py [--notices OUT_FILE]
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
SOURCE_DIRS = ["core", "plugins", "apps", "tests", "python", "tools"]
SOURCE_EXTS = {".h", ".hpp", ".cpp", ".cc", ".py"}
DEPS_FILE = "third_party/dependencies.json"
SKIP_PARTS = {"third_party", "build", "__pycache__", ".venv"}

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


# Development-only tools that never ship (test runners, linters).
PY_DEV_TOOLS = {"pytest", "ruff"}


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
