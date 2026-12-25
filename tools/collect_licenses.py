#!/usr/bin/env python3
# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""按 cmake --install 装出来的目录汇总第三方许可证，生成 THIRD-PARTY-NOTICES.txt。

用法：
  python3 tools/collect_licenses.py --version 0.1.0 --out <输出文件>
      [--vcpkg-installed <编译目录>/vcpkg_installed] [--vc-redist <版本>]
      [--registry <dependencies.json>] <装好的目录>...

只收实际装进安装包的组件（licenses/ 下的子目录），核对 third_party/dependencies.json 里的
状态和用途；传入 --vcpkg-installed 时还会检查第三方 DLL（推理运行库和 Python 运行环境自带的除外），
都能对应到 vcpkg 包且带有 licenses/vcpkg/<包>/。输出为 UTF-8（无 BOM）、CRLF 换行。
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path, PurePosixPath
from typing import Any

_TOOLS_DIR = str(Path(__file__).resolve().parent)
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)

from check_licenses import norm  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_REGISTRY = ROOT / "third_party/dependencies.json"

DISALLOWED_USES = frozenset({"training-only", "tooling-only", "weights"})
BUNDLED_IN_RE = re.compile(r"\(bundled\s+in\s+([^)]+)\)", re.IGNORECASE)
VC_REDIST_NAME = "Microsoft Visual C++ Redistributable"
VC_REDIST_NOTE = "安装程序在缺少或版本较旧时把它作为独立的系统组件装上，许可条款见它自己的安装程序"
SKIP_DLL_PREFIXES = (
    ("bin", "plugins", "onnxruntime"),
    ("bin", "plugins", "openvino"),
    ("bin", "python"),
)
# 不从 vcpkg 来、装在 bin/ 里的第三方 DLL，和它在 licenses/ 下的目录。
OTHER_DLL_LICENSES = {
    "libssl-3-x64.dll": "openssl",
    "libcrypto-3-x64.dll": "openssl",
}


@dataclass(frozen=True)
class LicenseFileData:
    """单个许可证文件（相对安装目录的 POSIX 路径与原始字节）。"""

    rel_posix: str
    data: bytes
    source: Path

    @property
    def windows_path(self) -> str:
        return self.rel_posix.replace("/", "\\")


@dataclass(frozen=True)
class NoticeEntry:
    """清单中的一条第三方组件记录。"""

    name: str
    license: str
    url: str
    files: tuple[LicenseFileData, ...] = ()
    version: str | None = None
    note: str | None = None


@dataclass
class CollectedLicenses:
    """合并多个安装目录后的 licenses/ 视图。"""

    # 键为子目录标识："OpenInspect"、"ui"、"vcpkg/<pkg>" 或 "<name>"
    subdirs: dict[str, dict[str, LicenseFileData]] = field(default_factory=dict)


def _collect_subdir_files(
    subdir_path: Path,
    key: str,
    merged: CollectedLicenses,
    errors: list[str],
) -> None:
    bucket = merged.subdirs.setdefault(key, {})
    for file_path in sorted(p for p in subdir_path.rglob("*") if p.is_file()):
        rel_in_subdir = file_path.relative_to(subdir_path).as_posix()
        rel_posix = f"licenses/{key}/{rel_in_subdir}"
        data = file_path.read_bytes()
        existing = bucket.get(rel_posix)
        if existing is not None:
            if existing.data != data:
                errors.append(
                    f"conflicting content for '{rel_posix}': "
                    f"'{existing.source}' differs from '{file_path}'"
                )
        else:
            bucket[rel_posix] = LicenseFileData(rel_posix=rel_posix, data=data, source=file_path)


def scan_install_dirs(
    install_dirs: list[Path],
    errors: list[str],
) -> CollectedLicenses:
    """合并多个安装目录中的 licenses/ 子目录，检查冲突与空目录。"""
    merged = CollectedLicenses()
    saw_vcpkg_root = False
    saw_vcpkg_pkg = False

    for root in install_dirs:
        if not root.is_dir():
            errors.append(f"install directory does not exist or is not a directory: '{root}'")
            continue
        lic_root = root / "licenses"
        if not lic_root.exists():
            # 某些组件目录（例如只装插件和 DLL 的 camera 组件）不含 licenses/，属正常情况。
            continue
        if not lic_root.is_dir():
            errors.append(f"'{lic_root}' is not a directory")
            continue

        for entry in sorted(lic_root.iterdir(), key=lambda p: p.name):
            if not entry.is_dir():
                continue
            if entry.name == "vcpkg":
                saw_vcpkg_root = True
                for pkg_dir in sorted(entry.iterdir(), key=lambda p: p.name):
                    if not pkg_dir.is_dir():
                        continue
                    saw_vcpkg_pkg = True
                    _collect_subdir_files(pkg_dir, f"vcpkg/{pkg_dir.name}", merged, errors)
            else:
                _collect_subdir_files(entry, entry.name, merged, errors)

    if saw_vcpkg_root and not saw_vcpkg_pkg:
        errors.append("empty license directory: 'licenses/vcpkg'")

    for key, files in sorted(merged.subdirs.items()):
        if not files:
            errors.append(f"empty license directory: 'licenses/{key}'")

    return merged


def _validate_dependency(dep: dict[str, Any], context: str, errors: list[str]) -> bool:
    name = str(dep.get("name", ""))
    status = dep.get("status")
    use = dep.get("use")
    ok = True
    if status != "approved":
        errors.append(f"{context}: dependency '{name}' has status '{status}', expected 'approved'")
        ok = False
    if use in DISALLOWED_USES:
        errors.append(f"{context}: dependency '{name}' has use '{use}', which must not be shipped")
        ok = False
    return ok


def match_dependencies(
    merged: CollectedLicenses,
    deps: list[dict[str, Any]],
    vc_redist_version: str | None,
    errors: list[str],
) -> list[NoticeEntry]:
    """把合并后的 licenses/ 子目录逐一对应到登记表，并校验状态和用途。"""
    exact_by_name: dict[str, dict[str, Any]] = {}
    by_norm: dict[str, list[dict[str, Any]]] = {}
    bundled_by_norm: dict[str, list[dict[str, Any]]] = {}

    for dep in deps:
        dep_name = str(dep.get("name", ""))
        exact_by_name[dep_name] = dep
        bundled_match = BUNDLED_IN_RE.search(dep_name)
        if bundled_match:
            target_norm = norm(bundled_match.group(1))
            bundled_by_norm.setdefault(target_norm, []).append(dep)
        else:
            by_norm.setdefault(norm(dep_name), []).append(dep)

    entries: list[NoticeEntry] = []

    for key, file_map in sorted(merged.subdirs.items()):
        files = tuple(file_map[k] for k in sorted(file_map))
        if key == "OpenInspect":
            # 本项目自身放在输出开头，不列入第三方清单。
            continue

        if key.startswith("vcpkg/"):
            pkg = key[len("vcpkg/") :]
            dep = exact_by_name.get(pkg)
            if dep is None:
                errors.append(f"licenses/{key}: vcpkg package '{pkg}' is not in the registry")
                continue
            if _validate_dependency(dep, f"licenses/{key}", errors):
                entries.append(
                    NoticeEntry(
                        name=str(dep["name"]),
                        license=str(dep["license"]),
                        url=str(dep.get("url", "")),
                        files=files,
                    )
                )
            continue

        if key == "ui":
            ui_deps = [
                d for d in deps if d.get("kind") == "npm" and d.get("use") == "link-static"
            ]
            if not ui_deps:
                errors.append("licenses/ui: no npm link-static dependencies found in the registry")
                continue
            for dep in ui_deps:
                if _validate_dependency(dep, "licenses/ui", errors):
                    entries.append(
                        NoticeEntry(
                            name=str(dep["name"]),
                            license=str(dep["license"]),
                            url=str(dep.get("url", "")),
                            files=files,
                        )
                    )
            continue

        key_norm = norm(key)
        matched = list(by_norm.get(key_norm, []))
        if not matched:
            errors.append(f"licenses/{key}: no matching entry found in the registry")
            continue
        matched.extend(bundled_by_norm.get(key_norm, []))
        for dep in matched:
            if _validate_dependency(dep, f"licenses/{key}", errors):
                entries.append(
                    NoticeEntry(
                        name=str(dep["name"]),
                        license=str(dep["license"]),
                        url=str(dep.get("url", "")),
                        files=files,
                    )
                )

    if vc_redist_version is not None:
        vc_dep = exact_by_name.get(VC_REDIST_NAME)
        if vc_dep is None:
            errors.append(f"--vc-redist: '{VC_REDIST_NAME}' is not in the registry")
        elif _validate_dependency(vc_dep, "--vc-redist", errors):
            entries.append(
                NoticeEntry(
                    name=str(vc_dep["name"]),
                    license=str(vc_dep["license"]),
                    url=str(vc_dep.get("url", "")),
                    version=vc_redist_version,
                    note=VC_REDIST_NOTE,
                )
            )

    entries.sort(key=lambda e: (e.name.lower(), e.name))
    return entries


def _load_vcpkg_dll_owners(vcpkg_installed: Path, errors: list[str]) -> dict[str, set[str]] | None:
    """读取 vcpkg_installed/vcpkg/info/*.list，建立 DLL 文件名（小写）到包名集合的映射。"""
    info_dir = vcpkg_installed / "vcpkg" / "info"
    if not info_dir.is_dir():
        errors.append(f"vcpkg info directory not found: '{info_dir}'")
        return None

    list_files = sorted(info_dir.glob("*.list"))
    if not list_files:
        errors.append(f"no vcpkg package .list files found in '{info_dir}'")
        return None

    dll_to_pkgs: dict[str, set[str]] = {}
    for list_file in list_files:
        pkg = list_file.stem.split("_", 1)[0]
        if not pkg:
            continue
        for raw_line in list_file.read_text(encoding="utf-8", errors="replace").splitlines():
            line = raw_line.strip().replace("\\", "/")
            if not line or not line.lower().endswith(".dll"):
                continue
            dll_name = PurePosixPath(line).name.lower()
            dll_to_pkgs.setdefault(dll_name, set()).add(pkg)
    return dll_to_pkgs


def _is_skipped_dll(rel_parts_lower: tuple[str, ...]) -> bool:
    if rel_parts_lower[-1].startswith("oi_"):
        return True
    for prefix in SKIP_DLL_PREFIXES:
        if len(rel_parts_lower) > len(prefix) and rel_parts_lower[: len(prefix)] == prefix:
            return True
    return False


def check_vcpkg_dlls(
    install_dirs: list[Path],
    merged: CollectedLicenses,
    vcpkg_installed: Path,
    errors: list[str],
) -> None:
    """检查安装目录里的每个第三方 DLL 都带着许可证（vcpkg 包的，或者 OTHER_DLL_LICENSES 里的）。"""
    dll_to_pkgs = _load_vcpkg_dll_owners(vcpkg_installed, errors)
    if dll_to_pkgs is None:
        return

    seen_rel: set[str] = set()
    for root in install_dirs:
        if not root.is_dir():
            continue
        for dll_path in sorted(p for p in root.rglob("*") if p.is_file()):
            if dll_path.suffix.lower() != ".dll":
                continue
            rel = dll_path.relative_to(root)
            rel_posix = rel.as_posix()
            rel_parts_lower = tuple(part.lower() for part in rel.parts)
            if _is_skipped_dll(rel_parts_lower):
                continue
            if rel_posix.lower() in seen_rel:
                continue
            seen_rel.add(rel_posix.lower())

            other = OTHER_DLL_LICENSES.get(rel_parts_lower[-1])
            if other is not None:
                if other not in merged.subdirs:
                    errors.append(f"DLL '{rel_posix}': licenses/{other}/ is missing")
                continue

            owners = dll_to_pkgs.get(rel_parts_lower[-1])
            if not owners:
                errors.append(
                    f"DLL '{rel_posix}' does not belong to any installed vcpkg package in "
                    f"'{vcpkg_installed}'"
                )
                continue
            if not any(f"vcpkg/{pkg}" in merged.subdirs for pkg in owners):
                pkg_list = ", ".join(sorted(owners))
                errors.append(
                    f"DLL '{rel_posix}' belongs to vcpkg package(s) [{pkg_list}], "
                    f"but licenses/vcpkg/<package>/ is missing"
                )


def _decode_license_lines(file_data: LicenseFileData) -> list[str]:
    try:
        text = file_data.data.decode("utf-8")
    except UnicodeDecodeError:
        print(
            f"warning: '{file_data.rel_posix}' ({file_data.source}) is not valid UTF-8, "
            "decoding as cp1252",
            file=sys.stderr,
        )
        text = file_data.data.decode("cp1252", errors="replace")
    if text.startswith("\ufeff"):
        text = text[1:]
    return text.splitlines()


def render_notices(
    version: str,
    entries: list[NoticeEntry],
    openinspect_files: tuple[LicenseFileData, ...] = (),
) -> str:
    """按固定顺序生成 THIRD-PARTY-NOTICES.txt 文本（返回 CRLF 换行字符串）。"""
    lines: list[str] = [
        f"OpenInspect {version}",
        "License: Apache-2.0",
        "Full license text: licenses\\OpenInspect\\",
    ]
    if openinspect_files:
        joined = ", ".join(f.windows_path for f in openinspect_files)
        lines.append(f"Project files: {joined}")

    lines.extend(
        [
            "",
            "Third-Party Notices",
            "=" * 72,
            "",
        ]
    )

    for entry in entries:
        lines.append(entry.name)
        if entry.version is not None:
            lines.append(f"  Version: {entry.version}")
        lines.append(f"  License: {entry.license}")
        if entry.url:
            lines.append(f"  Source:  {entry.url}")
        if entry.files:
            file_paths = ", ".join(f.windows_path for f in entry.files)
            lines.append(f"  Files:   {file_paths}")
        if entry.note is not None:
            lines.append(f"  Note:    {entry.note}")
        lines.append("")

    # 按清单同样的顺序附上每个许可证文件的全文，同一文件（例如 ui/licenses.txt 或 bundled 组件）
    # 只附一次。
    ordered_files: list[LicenseFileData] = []
    seen_paths: set[str] = set()
    for entry in entries:
        for file_data in entry.files:
            if file_data.rel_posix not in seen_paths:
                seen_paths.add(file_data.rel_posix)
                ordered_files.append(file_data)

    if ordered_files:
        lines.extend(
            [
                "=" * 72,
                "License Texts",
                "=" * 72,
                "",
            ]
        )
        for file_data in ordered_files:
            lines.append("-" * 72)
            lines.append(file_data.windows_path)
            lines.append("-" * 72)
            lines.extend(_decode_license_lines(file_data))
            lines.append("")

    return "\r\n".join(lines).rstrip("\r\n") + "\r\n"


def collect_notices(
    version: str,
    install_dirs: list[Path],
    registry_path: Path = DEFAULT_REGISTRY,
    vcpkg_installed: Path | None = None,
    vc_redist_version: str | None = None,
) -> tuple[str | None, list[str]]:
    """执行扫描、核对与渲染，返回 (输出文本或 None, 错误列表)。"""
    errors: list[str] = []
    if not registry_path.is_file():
        return None, [f"registry file not found: '{registry_path}'"]

    try:
        registry_data = json.loads(registry_path.read_text(encoding="utf-8"))
        deps = registry_data["dependencies"]
    except (OSError, json.JSONDecodeError, KeyError, TypeError) as exc:
        return None, [f"cannot parse registry '{registry_path}': {exc}"]

    merged = scan_install_dirs(install_dirs, errors)
    entries = match_dependencies(merged, deps, vc_redist_version, errors)
    if vcpkg_installed is not None:
        check_vcpkg_dlls(install_dirs, merged, vcpkg_installed, errors)

    if errors:
        return None, errors

    openinspect_map = merged.subdirs.get("OpenInspect", {})
    openinspect_files = tuple(openinspect_map[k] for k in sorted(openinspect_map))
    return render_notices(version, entries, openinspect_files), []


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        description="汇总安装目录中的第三方许可证，生成 THIRD-PARTY-NOTICES.txt"
    )
    ap.add_argument("--version", required=True, help="OpenInspect 版本号，例如 0.1.0")
    ap.add_argument("--out", required=True, type=Path, help="输出的 THIRD-PARTY-NOTICES.txt 路径")
    ap.add_argument(
        "--vcpkg-installed",
        type=Path,
        default=None,
        help="vcpkg_installed 目录；给出时会检查安装目录中所有第三方 DLL",
    )
    ap.add_argument(
        "--vc-redist",
        default=None,
        help="打包携带的 VC++ 运行库版本号；给出时在清单中加入该项",
    )
    ap.add_argument(
        "--registry",
        type=Path,
        default=DEFAULT_REGISTRY,
        help="第三方依赖登记表 JSON 路径（默认 third_party/dependencies.json）",
    )
    ap.add_argument(
        "install_dirs",
        nargs="+",
        type=Path,
        help="一个或多个 cmake --install 输出目录",
    )
    return ap


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    text, errors = collect_notices(
        version=args.version,
        install_dirs=args.install_dirs,
        registry_path=args.registry,
        vcpkg_installed=args.vcpkg_installed,
        vc_redist_version=args.vc_redist,
    )
    if errors or text is None:
        print("collect_licenses FAILED:", file=sys.stderr)
        for msg in errors:
            print(f"  - {msg}", file=sys.stderr)
        return 1

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(text.encode("utf-8"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
