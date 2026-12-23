#!/usr/bin/env python3
# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""重新生成训练环境的包清单 python/oi_tools/training_packages.json。

训练电脑上点“安装训练环境”时，按这份清单下载，逐个核对 SHA256（python/oi_tools/training_env.py）。
包和版本按 python/pyproject.toml 的 detect-train、anomaly 两项由 uv 解出来，只管 Windows x64。
PyTorch 有两份，没有 NVIDIA 显卡的用 PyPI 上的 CPU 版，有的用 PyTorch 自己的下载站上的 CUDA 版。

    python3 tools/update_training_packages.py [--exclude-newer 2026-12-24] [--check-mirrors]

要能连上 pypi.org、files.pythonhosted.org、download.pytorch.org，PATH 里要有 uv。
--check-mirrors 另外看清单里每个文件在国内镜像上有没有、大小对不对。
升级以后要在 Windows 上真的装一遍、训练一次再合并。
"""
from __future__ import annotations

import argparse
import hashlib
import html
import json
import re
import subprocess
import sys
import tempfile
import urllib.parse
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = ROOT / "python" / "oi_tools" / "training_packages.json"
PYTHON_VERSION = "3.12.16"
CUDA = "cu132"
# av 的安装包带 GPL 的 libx264、libx265，训练和转换都不用它（third_party/dependencies.json）。
OVERRIDES = "av ; sys_platform == 'never'\n"
PYPI_FILES = "https://files.pythonhosted.org/packages/"
TORCH_FILES = "https://download.pytorch.org/whl/"
# 越靠前越合适；都不合的才用源码包。
WHEEL_TAGS = [
    r"-cp312-cp312-win_amd64\.whl$",
    r"-cp3(1[0-2]|[0-9])-abi3-win_amd64\.whl$",
    r"-py3-none-win_amd64\.whl$",
    r"-(py2\.py3|py3)-none-any\.whl$",
]


def fetch(url: str) -> bytes:
    with urllib.request.urlopen(url, timeout=60) as response:
        return bytes(response.read())


def file_size(url: str) -> int:
    request = urllib.request.Request(url, method="HEAD")
    with urllib.request.urlopen(request, timeout=60) as response:
        return int(response.headers["Content-Length"])


def resolve(torch_backend: str | None, exclude_newer: str | None) -> dict[str, str]:
    """用 uv 解出每个包的版本。"""
    with tempfile.TemporaryDirectory() as tmp:
        overrides = Path(tmp) / "overrides.txt"
        overrides.write_text(OVERRIDES, encoding="utf-8")
        command = ["uv", "pip", "compile", str(ROOT / "python" / "pyproject.toml")]
        command += ["--extra", "detect-train", "--extra", "anomaly", "--no-header", "--no-annotate"]
        command += ["--override", str(overrides), "--python-version", PYTHON_VERSION]
        command += ["--python-platform", "x86_64-pc-windows-msvc", "--no-config", "--quiet"]
        if torch_backend is not None:
            command += ["--torch-backend", torch_backend]
        if exclude_newer is not None:
            command += ["--exclude-newer", exclude_newer]
        text = subprocess.run(command, check=True, stdout=subprocess.PIPE, text=True).stdout
    return dict(re.findall(r"^([a-z0-9-]+)==(\S+)", text, re.MULTILINE))


def best_file(names: list[str]) -> str:
    for tag in WHEEL_TAGS:
        for name in names:
            if re.search(tag, name):
                return name
    return next(name for name in names if name.endswith(".tar.gz"))


def pypi_file(name: str, version: str) -> dict[str, Any]:
    files = {
        f["filename"]: f
        for f in json.loads(fetch(f"https://pypi.org/pypi/{name}/{version}/json"))["urls"]
        if not f["yanked"]
    }
    chosen = files[best_file(list(files))]
    path = "pypi:" + chosen["url"].removeprefix(PYPI_FILES)
    return {"file": path, "size": chosen["size"], "sha256": chosen["digests"]["sha256"]}


def torch_file(name: str, version: str) -> dict[str, Any]:
    page = html.unescape(fetch(f"{TORCH_FILES}{CUDA}/{name}/").decode())
    links = {
        urllib.parse.unquote(path).rsplit("/", 1)[-1]: digest
        for path, digest in re.findall(r'href="([^"#]+)#sha256=([0-9a-f]{64})"', page)
    }
    chosen = best_file([link for link in links if link.startswith(f"{name}-{version}-")])
    path = f"{CUDA}/{urllib.parse.quote(chosen)}"
    return {"file": "torch:" + path, "size": file_size(TORCH_FILES + path), "sha256": links[chosen]}


def collect(exclude_newer: str | None) -> dict[str, Any]:
    versions = {"cpu": resolve(None, exclude_newer), "cuda": resolve(CUDA, exclude_newer)}
    wanted = []
    for name in sorted(versions["cpu"].keys() | versions["cuda"].keys()):
        cpu, cuda = versions["cpu"].get(name), versions["cuda"].get(name)
        if cpu == cuda:
            wanted.append((name, cpu, None))
        else:
            wanted += [(name, v, device) for v, device in ((cpu, "cpu"), (cuda, "cuda")) if v]

    def describe(item: tuple[str, str, str | None]) -> dict[str, Any]:
        name, version, device = item
        entry: dict[str, Any] = {"name": name, "version": version}
        if device is not None:
            entry["device"] = device
        return {**entry, **(torch_file if "+" in version else pypi_file)(name, version)}

    with ThreadPoolExecutor(8) as pool:
        packages = list(pool.map(describe, wanted))
    digest = hashlib.sha256(json.dumps([PYTHON_VERSION, packages]).encode()).hexdigest()
    return {"version": digest[:12], "python": PYTHON_VERSION, "packages": packages}


def save(manifest: dict[str, Any]) -> None:
    lines = ",\n".join(f"    {json.dumps(p)}" for p in manifest["packages"])
    head = "".join(f'  "{key}": {json.dumps(manifest[key])},\n' for key in ("version", "python"))
    MANIFEST.write_text(f'{{\n{head}  "packages": [\n{lines}\n  ]\n}}\n', encoding="utf-8")


def check_mirrors(packages: list[dict[str, Any]]) -> int:
    sys.path.insert(0, str(ROOT / "python"))
    from oi_tools.training_env import SOURCES, file_url

    def problem(package: dict[str, Any]) -> str | None:
        url = file_url(SOURCES["china"], package["file"])
        try:
            size = file_size(url)
        except OSError as exc:
            return f"{url}: {exc}"
        return None if size == package["size"] else f"{url}: {size} bytes, not {package['size']}"

    with ThreadPoolExecutor(8) as pool:
        problems = [p for p in pool.map(problem, packages) if p is not None]
    print("\n".join(problems) or "all files are on the mirrors")
    return len(problems)


def main() -> int:
    parser = argparse.ArgumentParser(description=(__doc__ or "").splitlines()[0])
    parser.add_argument("--exclude-newer", help="只用这个日期以前发布的包")
    parser.add_argument("--check-mirrors", action="store_true", help="看国内镜像上文件齐不齐")
    args = parser.parse_args()
    manifest = collect(args.exclude_newer)
    save(manifest)
    for device in ("cpu", "cuda"):
        sizes = [p["size"] for p in manifest["packages"] if p.get("device", device) == device]
        print(f"{device}: {len(sizes)} packages, {sum(sizes) / 1e6:.0f} MB to download")
    return min(1, check_mirrors(manifest["packages"])) if args.check_mirrors else 0


if __name__ == "__main__":
    sys.exit(main())
