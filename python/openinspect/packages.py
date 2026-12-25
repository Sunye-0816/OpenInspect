# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""装、删脚本要用的别的包，由 C++ 那边（apps/python_host/packages.cpp）起。

    python -I -X utf8 packages.py

标准输入上一行 JSON，说现在有哪些、要加哪些、删哪个：

    {"installed": [.whl 的路径], "add": [{"path", "name": 原来的文件名}], "remove": 包名或者 null,
     "into": 一个空目录}

把加了、删了以后的整套包装进 into：wheels/ 是 .whl 文件，下次再改时要用；site/ 是装好的。原来的那套
不动，用哪套由 C++ 那边定。标准输出上一行 JSON 答，出错时 into 里的没用了：

    {"packages": [{"name", "version", "file", "sha256", "size_bytes"}]}，要删的本来就没装时是 null
    {"error": {"reason", "message", "names"}}，reason 见 docs/api/service-api.md 3.32

只认 .whl，不联网，不运行包里的代码。文件名、依赖、系统对不对得上用 pip 自带的 packaging 看，和 pip
的规则一样。
"""
from __future__ import annotations

import compileall
import hashlib
import importlib.metadata
import json
import os
import platform
import re
import shutil
import sys
import zipfile
from collections.abc import Collection, Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path, PurePosixPath
from typing import Any

from pip._vendor.packaging.requirements import Requirement
from pip._vendor.packaging.specifiers import SpecifierSet
from pip._vendor.packaging.tags import sys_tags
from pip._vendor.packaging.utils import canonicalize_name, parse_wheel_filename
from pip._vendor.packaging.version import InvalidVersion, Version

# 软件带的是不要界面的那种，里面的 cv2 是一样的，算它也有。
_SAME_PACKAGE = {"opencv-python": "opencv-python-headless"}


class Refused(Exception):
    def __init__(self, reason: str, message: str, names: Sequence[str] = ()) -> None:
        super().__init__(message)
        self.reason = reason
        self.names = list(names)


@dataclass(frozen=True)
class Wheel:
    path: Path
    file: str  # 合规则的文件名
    name: str  # 作者起的名字，给人看的
    version: Version
    requires: tuple[Requirement, ...]

    @property
    def key(self) -> str:
        return canonicalize_name(self.name)

    def needs(self, extras: Collection[str]) -> list[Requirement]:
        """在这台电脑上要哪些别的包。extras 是要它的人写在方括号里的，如 foo[bar]。"""
        environments = [{"extra": extra} for extra in ("", *extras)]
        return [
            r
            for r in self.requires
            if r.marker is None or any(r.marker.evaluate(e) for e in environments)
        ]


def bundled() -> dict[str, Version]:
    """软件自带的包。"""
    found = {}
    for dist in importlib.metadata.distributions():
        try:
            found[canonicalize_name(dist.name)] = Version(dist.version)
        except InvalidVersion:  # 开发时用的 Python 里什么都可能有
            continue
    for other, ours in _SAME_PACKAGE.items():
        if ours in found:
            found.setdefault(other, found[ours])
    return found


def read_wheel(path: Path, file: str) -> Wheel:
    file = re.sub(r"\s*\(\d+\)(?=\.whl$)", "", file)  # 浏览器下第二次时加的 “ (1)”
    if not re.fullmatch(r"[\w.+!-]+\.whl", file):
        raise Refused("bad_package", f"{file} is not a .whl file")
    try:
        name, version, _, tags = parse_wheel_filename(file)
        (dist,) = importlib.metadata.distributions(path=[str(path)])
        wheel = Wheel(
            path,
            file,
            dist.metadata["Name"],
            Version(dist.version),
            tuple(Requirement(r) for r in dist.requires or ()),
        )
        python = SpecifierSet(dist.metadata["Requires-Python"] or "")
    except Exception as e:  # 文件是坏的，什么错都可能有
        raise Refused("bad_package", f"{file} is not a valid wheel: {e}") from e
    if (wheel.key, wheel.version) != (name, version):
        raise Refused(
            "bad_package", f"{file} was renamed, it holds {wheel.name} {wheel.version}"
        )
    ours = list(sys_tags())
    if tags.isdisjoint(ours) or not python.contains(platform.python_version()):
        raise Refused(
            "bad_package",
            f"{file} is for another system or Python, "
            f"this one is Python {platform.python_version()} on {ours[0].platform}",
        )
    return wheel


def unmet(wheels: Mapping[str, Wheel], ours: Mapping[str, Version]) -> list[tuple[str, str]]:
    """还缺什么：（哪个包，它要什么）。"""
    found: list[tuple[str, str]] = []
    todo: list[tuple[str, frozenset[str]]] = [(key, frozenset()) for key in wheels]
    seen = set(todo)
    while todo:
        key, extras = todo.pop(0)
        for need in wheels[key].needs(extras):
            needed = canonicalize_name(need.name)
            wanted = f"{need.name}{need.specifier}"
            if needed in ours:
                if not need.specifier.contains(ours[needed], prereleases=True):
                    raise Refused(
                        "bad_package",
                        f"{wheels[key].name} {wheels[key].version} needs {wanted}, "
                        f"but the software comes with {need.name} {ours[needed]}",
                    )
            elif needed in wheels and need.specifier.contains(
                wheels[needed].version, prereleases=True
            ):
                item = (needed, frozenset(need.extras))
                if item not in seen:
                    seen.add(item)
                    todo.append(item)
            else:
                found.append((wheels[key].name, wanted))
    return found


def unpack(wheel: Wheel, site: Path) -> None:
    """装一个 .whl。它就是一个压缩包，只有 <名字>.data/ 里的要换地方，那里面别的几种用不上。"""
    with zipfile.ZipFile(wheel.path) as archive:
        for item in archive.infolist():
            parts = PurePosixPath(item.filename).parts
            if parts and parts[0].endswith(".data"):
                if len(parts) < 3 or parts[1] not in ("purelib", "platlib"):
                    continue
                item.filename = "/".join(parts[2:]) + ("/" if item.is_dir() else "")
            archive.extract(item, site)  # 去掉了 .. 和盘符，出不了 site


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        while block := f.read(1 << 20):
            digest.update(block)
    return digest.hexdigest()


def install(wheels: Mapping[str, Wheel], into: Path) -> list[dict[str, Any]]:
    site, files = into / "site", into / "wheels"
    site.mkdir()
    files.mkdir()
    packages = []
    for wheel in sorted(wheels.values(), key=lambda w: w.key):
        unpack(wheel, site)
        kept = files / wheel.file
        try:
            os.link(wheel.path, kept)  # 大的有几个 GB，能不拷就不拷
        except OSError:
            shutil.copyfile(wheel.path, kept)
        packages.append(
            {
                "name": wheel.name,
                "version": str(wheel.version),
                "file": wheel.file,
                "sha256": _sha256(kept),
                "size_bytes": kept.stat().st_size,
            }
        )
    # 跑脚本的账号写不了这里，先编译好。有的包里带着故意写错的文件，编不了的不管。
    compileall.compile_dir(site, quiet=2)
    return packages


def change(request: Mapping[str, Any]) -> list[dict[str, Any]] | None:
    ours = bundled()
    wheels: dict[str, Wheel] = {}
    for path in map(Path, request["installed"]):
        wheel = read_wheel(path, path.name)
        wheels[wheel.key] = wheel

    added: set[str] = set()
    for item in request["add"]:
        wheel = read_wheel(Path(item["path"]), item["name"])
        if wheel.key in ours:
            raise Refused("bad_package", f"{wheel.name} comes with the software")
        if wheel.key in added:
            raise Refused("bad_package", f"there are two files of {wheel.name}")
        added.add(wheel.key)
        wheels[wheel.key] = wheel

    removed = request["remove"]
    if removed is not None:
        key = canonicalize_name(removed)
        if key in ours:
            raise Refused("bad_package", f"{removed} comes with the software")
        if wheels.pop(key, None) is None:
            return None

    found = unmet(wheels, ours)
    if found:
        # 本来是不缺的：删的时候缺了就是有人要用它。
        reason = "missing_packages" if removed is None else "package_in_use"
        names = {wanted if removed is None else who for who, wanted in found}
        message = ", ".join(f"{who} needs {wanted}" for who, wanted in found)
        raise Refused(reason, message, sorted(names, key=str.lower))
    return install(wheels, Path(request["into"]))


def main() -> None:
    request = json.loads(sys.stdin.buffer.readline())
    try:
        reply: dict[str, Any] = {"packages": change(request)}
    except Refused as e:
        reply = {"error": {"reason": e.reason, "message": str(e), "names": e.names}}
    sys.stdout.write(json.dumps(reply) + "\n")


if __name__ == "__main__":
    main()
