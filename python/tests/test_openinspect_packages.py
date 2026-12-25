# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""装、删脚本要用的别的包（openinspect/packages.py）：像 C++ 那边一样起进程来问，.whl 现做。"""
from __future__ import annotations

import importlib.metadata
import json
import subprocess
import sys
import sysconfig
import zipfile
from collections.abc import Sequence
from pathlib import Path
from typing import Any

import pytest

pytest.importorskip("pip", reason="装包要用解释器自带的 pip")

PROGRAM = Path(__file__).parents[1] / "openinspect" / "packages.py"


def make_wheel(
    directory: Path,
    name: str,
    version: str = "1.0",
    requires: Sequence[str] = (),
    files: dict[str, str] | None = None,
    tag: str = "py3-none-any",
    python: str = ">=3.8",
) -> Path:
    module = name.lower().replace("-", "_")
    directory.mkdir(parents=True, exist_ok=True)
    path = directory / f"{module}-{version}-{tag}.whl"
    metadata = f"Metadata-Version: 2.1\nName: {name}\nVersion: {version}\n"
    metadata += f"Requires-Python: {python}\n"
    metadata += "".join(f"Requires-Dist: {r}\n" for r in requires)
    with zipfile.ZipFile(path, "w") as archive:
        for file, text in (files or {f"{module}/__init__.py": f"VERSION = {version!r}\n"}).items():
            archive.writestr(file, text)
        archive.writestr(f"{module}-{version}.dist-info/METADATA", metadata)
        archive.writestr(
            f"{module}-{version}.dist-info/WHEEL",
            f"Wheel-Version: 1.0\nRoot-Is-Purelib: true\nTag: {tag}\n",
        )
    return path


class Store:
    """记着现在用哪一套，和 C++ 那边一样。"""

    def __init__(self, root: Path) -> None:
        self.root = root
        self.count = 0
        self.current: Path | None = None

    @property
    def site(self) -> Path:
        assert self.current is not None
        return self.current / "site"

    def ask(self, add: Sequence[Path | tuple[Path, str]] = (), remove: str | None = None) -> Any:
        self.count += 1
        into = self.root / f"装 {self.count}"
        into.mkdir(parents=True)
        items = [item if isinstance(item, tuple) else (item, item.name) for item in add]
        request = {
            "installed": [str(p) for p in sorted((self.current / "wheels").iterdir())]
            if self.current
            else [],
            "add": [{"path": str(path), "name": name} for path, name in items],
            "remove": remove,
            "into": str(into),
        }
        result = subprocess.run(
            [sys.executable, "-I", "-X", "utf8", str(PROGRAM)],
            input=json.dumps(request) + "\n",
            capture_output=True,
            text=True,
            encoding="utf-8",
        )
        assert result.returncode == 0, result.stderr
        reply = json.loads(result.stdout)
        if reply.get("packages") is not None:
            self.current = into
        return reply

    def run(self, code: str) -> str:
        """像 worker.py 那样把 site/ 放在最后，跑一段代码。"""
        code = f"import sys; sys.path.append({str(self.site)!r}); {code}"
        result = subprocess.run(
            [sys.executable, "-I", "-c", code], capture_output=True, text=True, check=True
        )
        return result.stdout.strip()


@pytest.fixture
def store(tmp_path: Path) -> Store:
    return Store(tmp_path / "包")


def refused(reply: dict[str, Any]) -> tuple[str, list[str]]:
    return reply["error"]["reason"], reply["error"]["names"]


def test_install_replace_and_remove(store: Store, tmp_path: Path) -> None:
    alpha = make_wheel(tmp_path / "下载", "Alpha-Tools", requires=["beta>=1.0,<3"])
    beta = make_wheel(tmp_path / "下载", "beta")

    # 缺的说清楚，补上一起装。
    reply = store.ask([alpha])
    assert refused(reply) == ("missing_packages", ["beta<3,>=1.0"])
    assert "Alpha-Tools needs beta" in reply["error"]["message"]
    packages = store.ask([alpha, beta])["packages"]
    assert [(p["name"], p["version"], p["file"]) for p in packages] == [
        ("Alpha-Tools", "1.0", "alpha_tools-1.0-py3-none-any.whl"),
        ("beta", "1.0", "beta-1.0-py3-none-any.whl"),
    ]
    assert packages[0]["size_bytes"] == alpha.stat().st_size and len(packages[0]["sha256"]) == 64
    assert store.run("import alpha_tools, beta; print(beta.VERSION)") == "1.0"
    assert list(store.site.glob("beta/__pycache__/*.pyc"))  # 编译好了

    # 同名的换成新的，别的还在；换成对不上的不行。
    beta2 = make_wheel(tmp_path / "下载", "beta", "2.0")
    assert [p["version"] for p in store.ask([beta2])["packages"]] == ["1.0", "2.0"]
    assert store.run("import alpha_tools, beta; print(beta.VERSION)") == "2.0"
    beta3 = make_wheel(tmp_path / "下载", "beta", "3.0")
    assert refused(store.ask([beta3])) == ("missing_packages", ["beta<3,>=1.0"])

    # 有人要用的不能删，名字怎么写都认。
    assert refused(store.ask(remove="Beta")) == ("package_in_use", ["Alpha-Tools"])
    assert [p["name"] for p in store.ask(remove="alpha.tools")["packages"]] == ["beta"]
    assert store.ask(remove="alpha-tools") == {"packages": None}
    assert store.ask(remove="beta") == {"packages": []}
    assert list(store.site.iterdir()) == []


def test_refuses_files_that_do_not_fit(store: Store, tmp_path: Path) -> None:
    def reason(*add: Path | tuple[Path, str]) -> str:
        reply = store.ask(add)
        assert reply["error"]["reason"] == "bad_package", reply
        return reply["error"]["message"]

    good = make_wheel(tmp_path, "good")
    assert "not a .whl file" in reason((good, "good-1.0.tar.gz"))
    assert "not a .whl file" in reason((good, "good-1.0-1/../../x-py3-none-any.whl"))
    assert "not a valid wheel" in reason((good, "good.whl"))
    assert "it holds good 1.0" in reason((good, "other-1.0-py3-none-any.whl"))
    broken = tmp_path / "broken-1.0-py3-none-any.whl"
    broken.write_bytes(b"not a zip file")
    assert "not a valid wheel" in reason(broken)
    assert "another system or Python" in reason(make_wheel(tmp_path, "old", tag="cp27-cp27m-win32"))
    assert "another system or Python" in reason(make_wheel(tmp_path, "future", python=">=4"))
    twice = (good, "good-1.0-1-py3-none-any.whl")
    assert "two files of good" in reason(good, twice)


def test_browser_copies_and_platform_wheels(store: Store, tmp_path: Path) -> None:
    good = make_wheel(tmp_path, "good")
    packages = store.ask([(good, "good-1.0-py3-none-any (1).whl")])["packages"]
    assert packages[0]["file"] == good.name

    platform = sysconfig.get_platform().replace("-", "_").replace(".", "_")
    if platform.startswith("macosx"):
        platform = "macosx_11_0_universal2"
    native = make_wheel(tmp_path, "native", tag=f"py3-none-{platform}")
    assert len(store.ask([native])["packages"]) == 2


def test_packages_of_the_software_stay(store: Store, tmp_path: Path) -> None:
    numpy = importlib.metadata.version("numpy")
    user = make_wheel(tmp_path, "user", requires=[f"numpy>={numpy}"])
    assert [p["name"] for p in store.ask([user])["packages"]] == ["user"]

    reply = store.ask([make_wheel(tmp_path, "numpy", "1.0")])
    assert refused(reply)[0] == "bad_package" and "comes with" in reply["error"]["message"]
    reply = store.ask([make_wheel(tmp_path, "old-user", requires=["numpy<1.5"])])
    assert refused(reply)[0] == "bad_package"
    assert reply["error"]["message"].endswith(f"but the software comes with numpy {numpy}")
    assert refused(store.ask(remove="numpy"))[0] == "bad_package"


def test_markers_and_extras(store: Store, tmp_path: Path) -> None:
    user = make_wheel(
        tmp_path,
        "user",
        requires=[
            "other[fast]",
            'ancient; python_version < "3"',
            'nice; extra == "nice"',
        ],
    )
    other = make_wheel(tmp_path, "other", requires=['speedup; extra == "fast"'])
    assert refused(store.ask([user, other])) == ("missing_packages", ["speedup"])
    speedup = make_wheel(tmp_path, "speedup")
    assert len(store.ask([user, other, speedup])["packages"]) == 3
    assert refused(store.ask(remove="speedup")) == ("package_in_use", ["other"])


def test_unpacks_only_what_is_imported(store: Store, tmp_path: Path) -> None:
    wheel = make_wheel(
        tmp_path,
        "parts",
        files={
            "parts/__init__.py": "from parts.native import X\n",
            "parts/broken.py": "def (:\n",
            "parts-1.0.data/platlib/parts/native.py": "X = 5\n",
            "parts-1.0.data/scripts/parts": "#!python\n",
            "../outside.py": "",
        },
    )
    store.ask([wheel])
    assert store.run("import parts; print(parts.X)") == "5"
    assert not (store.site / "parts-1.0.data").exists()
    assert not (store.site.parent / "outside.py").exists()
