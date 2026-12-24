# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""装训练环境：按包清单下载、核对、装好，再真的训练一次看能不能用。

由服务用 uv 带起来的 Python 运行，这时候还没有别的包，所以只用标准库。训练目录里：
  python/    uv 下载的 Python
  env/       装好的环境
  download/  下好的安装包，装好、试训通过才删，所以中途断了再点一次会接着来
  installing 从开始改 env/ 到试训通过之间的记号；开始时它还在，说明上次没装完，或者装好了
             不能用，env/ 要重来
清单 training_packages.json 由 tools/update_training_packages.py 生成。
"""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import threading
from collections.abc import Callable, Iterable, Mapping
from concurrent.futures import FIRST_EXCEPTION, ThreadPoolExecutor, wait
from importlib import metadata
from pathlib import Path
from typing import Any
from urllib.parse import unquote

from oi_tools.weight_download import fetch_file

MANIFEST = Path(__file__).with_name("training_packages.json")

# 从哪下载。文件都核对校验值，从哪下都一样。
SOURCES: dict[str, dict[str, str]] = {
    "official": {
        "pypi": "https://files.pythonhosted.org/packages/",
        "torch": "https://download.pytorch.org/whl/",
    },
    "china": {
        "pypi": "https://mirrors.aliyun.com/pypi/packages/",
        "torch": "https://mirrors.aliyun.com/pytorch-wheels/",
    },
}
_THREADS = 4

Package = Mapping[str, Any]


class EnvironmentBrokenError(RuntimeError):
    """包都下好了，但装不上，或者装好了不能用。原因在日志里。"""


class _Aborted(Exception):
    """别的文件已经下载失败了，这个不用再下。"""


def read_manifest() -> dict[str, Any]:
    manifest: dict[str, Any] = json.loads(MANIFEST.read_text(encoding="utf-8"))
    return manifest


def packages_for(manifest: Mapping[str, Any], device: str) -> list[Package]:
    """这台电脑要装的包。device 是 cuda 或 cpu，PyTorch 按它选。"""
    packages = [p for p in manifest["packages"] if p.get("device", device) == device]
    if not any(p["name"] == "torch" for p in packages):
        raise ValueError(f"the package list has no PyTorch for {device}")
    return packages


def file_url(source: str, file: str) -> str:
    """清单里的 file 是“<仓库>:<路径>”。"""
    repository, _, path = file.partition(":")
    return SOURCES[source][repository] + path


def file_name(package: Package) -> str:
    return unquote(str(package["file"]).rsplit("/", 1)[-1])


def env_python(env: Path) -> Path:
    return env / ("Scripts/python.exe" if sys.platform == "win32" else "bin/python")


def installed_packages(env: Path) -> dict[str, str]:
    """环境里已经装着的包和版本。"""
    pattern = "Lib/site-packages" if sys.platform == "win32" else "lib/python*/site-packages"
    found = metadata.distributions(path=[str(path) for path in env.glob(pattern)])
    return {re.sub(r"[-_.]+", "-", d.metadata["Name"]).lower(): d.version for d in found}


def _file_urls(source: str, file: str) -> list[str]:
    """按顺序试的地址：选的来源，然后是官方网站（镜像可能还没同步到最新的文件）。"""
    return list(dict.fromkeys(file_url(s, file) for s in (source, "official")))


def download_all(
    packages: Iterable[Package],
    directory: Path,
    source: str,
    proxy: str | None,
    on_bytes: Callable[[int, int], None],
) -> None:
    """把安装包都下到 directory，已经下好的不重下，没下完的接着下。on_bytes 收到一共下了多少。"""
    directory.mkdir(parents=True, exist_ok=True)
    # 大的先下：几条线一起下时，总时间就看最大的那个。
    pending = sorted(packages, key=lambda p: -int(p["size"]))
    total = sum(int(p["size"]) for p in pending)
    done = dict.fromkeys(map(file_name, pending), 0)
    lock = threading.Lock()
    failed = threading.Event()

    def report(name: str, size: int) -> None:
        if failed.is_set():
            raise _Aborted
        with lock:
            done[name] = size
            on_bytes(sum(done.values()), total)

    def download(package: Package) -> None:
        name, size = file_name(package), int(package["size"])
        target = directory / name
        try:
            if not target.exists():  # 只有核对过的才叫这个名字
                fetch_file(
                    urls=_file_urls(source, package["file"]),
                    target=target,
                    size_bytes=size,
                    algorithm="sha256",
                    digest=package["sha256"],
                    proxy=proxy,
                    on_bytes=lambda received, _: report(name, received),
                )
            report(name, size)
        except _Aborted:
            pass
        except BaseException:
            failed.set()
            raise

    with ThreadPoolExecutor(_THREADS) as pool:
        futures = [pool.submit(download, package) for package in pending]
        wait(futures, return_when=FIRST_EXCEPTION)
        for future in futures:
            future.cancel()
    for future in futures:
        if not future.cancelled():
            future.result()


def install_packages(
    uv: Path, root: Path, packages: Iterable[Package], removed: Iterable[str]
) -> None:
    """用下好的安装包装 env/，不联网。removed 是清单里已经没有的包。"""
    env, downloads = root / "env", root / "download"
    if not env_python(env).exists():
        _run_uv(uv, root, "venv", "--python", sys.executable, str(env))
    if names := sorted(removed):
        _run_uv(uv, root, "pip", "uninstall", "--python", str(env_python(env)), *names)
    files = [downloads / file_name(package) for package in packages]
    wheels = [file for file in files if file.suffix == ".whl"]
    # 只有源码的包要用已经装好的 setuptools 现编，所以放在后面。
    for batch in (wheels, [file for file in files if file.suffix != ".whl"]):
        if not batch:
            continue
        listed = root / "download" / "install.txt"
        by_file = {file_name(p): p["name"] for p in packages}
        lines = [f"{by_file[file.name]} @ {file.as_uri()}\n" for file in batch]
        listed.write_text("".join(lines), encoding="utf-8")
        options = ["--no-deps", "--no-index", "--no-build-isolation", "-r", str(listed)]
        _run_uv(uv, root, "pip", "install", "--python", str(env_python(env)), *options)


def _run_uv(uv: Path, root: Path, *args: str) -> None:
    command = [str(uv), *args, "--offline", "--no-config", "--cache-dir", str(root / "cache")]
    # 有的源码包的 setup.py 按系统编码读文件，中文 Windows 上会读不了。
    result = _run(command, {"PYTHONUTF8": "1"})
    if result != 0:
        raise EnvironmentBrokenError(f"uv {args[0]} {args[1]} exited with code {result}")


def _run(command: list[str], env: Mapping[str, str] | None = None) -> int:
    """运行一个程序，输出进日志。"""
    sys.stderr.flush()
    return subprocess.run(
        command,
        env={**os.environ, **(env or {})},
        stdin=subprocess.DEVNULL,
        stdout=sys.stderr.fileno(),
        check=False,
    ).returncode


def verify(root: Path, out: Path, device: str, weights: Path | None) -> dict[str, Any]:
    """在装好的环境里训练一次很小的，返回版本和能用的显卡（training_check.py）。"""
    result = out / "check.json"
    tools = Path(__file__).resolve().parents[1]
    code = (
        "import sys; sys.path.insert(0, sys.argv.pop(1)); "
        "from oi_tools.training_check import main; sys.exit(main())"
    )
    command = [str(env_python(root / "env")), "-I", "-X", "utf8", "-c", code, str(tools)]
    command += ["--out", str(out), "--device", device]
    command += [] if weights is None else ["--weights", str(weights)]
    code_returned = _run(command)
    if code_returned != 0 or not result.exists():
        raise EnvironmentBrokenError(
            f"the test training in the new environment exited with code {code_returned}"
        )
    report: dict[str, Any] = json.loads(result.read_text(encoding="utf-8"))
    return report


def install(
    *,
    root: Path,
    uv: Path,
    device: str,
    source: str,
    proxy: str | None,
    on_stage: Callable[[str], None],
    on_bytes: Callable[[int, int], None],
) -> str:
    """装好 root/env，返回里面 Python 的相对路径。已经装着的包版本没变就不动。

    之后要试训（verify），通过了再调用 finish。版本都对，文件也可能是坏的（比如让杀毒软件删了
    几个）：试训通不过时，下一次全部重装。
    """
    manifest = read_manifest()
    wanted = {str(p["name"]): p for p in packages_for(manifest, device)}
    env, mark = root / "env", root / "installing"
    if mark.exists() or not _same_python(env, manifest["python"]):
        shutil.rmtree(env, ignore_errors=True)
    installed = installed_packages(env)
    missing = [p for name, p in wanted.items() if installed.get(name) != p["version"]]
    on_stage("download")
    download_all(missing, root / "download", source, proxy, on_bytes)
    on_stage("install")
    mark.touch()
    install_packages(uv, root, missing, installed.keys() - wanted.keys())
    return env_python(env).relative_to(root).as_posix()


def finish(root: Path) -> None:
    """试训通过了：环境能用，安装包用不着了。"""
    (root / "installing").unlink(missing_ok=True)
    for used in ("download", "cache"):
        shutil.rmtree(root / used, ignore_errors=True)


def _same_python(env: Path, version: str) -> bool:
    try:
        config = (env / "pyvenv.cfg").read_text(encoding="utf-8")
    except OSError:
        return False
    return env_python(env).exists() and f"version_info = {version}" in config
