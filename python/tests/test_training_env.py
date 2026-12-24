# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""装训练环境（oi_tools.training_env）：下载走本机的 HTTP 服务，uv 用假的。"""
from __future__ import annotations

import hashlib
import http.server
import json
import re
import sys
import threading
from collections.abc import Iterator
from pathlib import Path
from typing import Any
from urllib.request import url2pathname

import pytest

from oi_tools import training_env as te
from oi_tools import weight_download, worker

VERSION = "3.12.16"


def package(name: str, version: str = "1.0", **more: Any) -> dict[str, Any]:
    data = f"{name} {version}".encode() * 1000
    wheel = f"{name}-{version}-py3-none-any.whl"
    digest = hashlib.sha256(data).hexdigest()
    entry = {"name": name, "version": version, "file": f"pypi:aa/{wheel.replace('+', '%2B')}"}
    return {**entry, "size": len(data), "sha256": digest, **more}


@pytest.fixture
def site(monkeypatch: pytest.MonkeyPatch) -> Iterator[dict[str, bytes]]:
    """包放在哪：路径 → 内容。请求过的 Range 记在 "ranges" 里。"""
    files: dict[str, bytes] = {"ranges": b""}

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self) -> None:
            data = files.get(self.path)
            if data is None:
                self.send_error(404)
                return
            start = int(self.headers.get("Range", "bytes=0-")[6:-1])
            files["ranges"] += f"{start} ".encode()
            self.send_response(206 if start else 200)
            self.send_header("Content-Length", str(len(data) - start))
            self.end_headers()
            self.wfile.write(data[start:])

        def log_message(self, *args: Any) -> None:
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{server.server_port}/"
    monkeypatch.setitem(te.SOURCES, "official", {"pypi": base, "torch": base + "whl/"})
    monkeypatch.setitem(te.SOURCES, "china", {"pypi": base + "cn/", "torch": base + "cn/whl/"})
    monkeypatch.setattr(weight_download.time, "sleep", lambda seconds: None)
    yield files
    server.shutdown()


def serve(site: dict[str, bytes], *packages: dict[str, Any]) -> None:
    for p in packages:
        path = p["file"].partition(":")[2]
        site["/" + path] = f"{p['name']} {p['version']}".encode() * 1000


def test_packages_for_this_computer() -> None:
    cpu, cuda = (package("torch", v, device=d) for v, d in (("2", "cpu"), ("2+cu132", "cuda")))
    manifest = {"packages": [package("numpy"), cpu, cuda]}
    assert [p["version"] for p in te.packages_for(manifest, "cpu")] == ["1.0", "2"]
    assert [p["version"] for p in te.packages_for(manifest, "cuda")] == ["1.0", "2+cu132"]
    assert te.file_name(cuda) == "torch-2+cu132-py3-none-any.whl"
    with pytest.raises(ValueError, match="no PyTorch for cuda"):
        te.packages_for({"packages": [cpu]}, "cuda")


def test_shipped_package_list() -> None:
    manifest = te.read_manifest()
    digest = hashlib.sha256(json.dumps([manifest["python"], manifest["packages"]]).encode())
    assert manifest["version"] == digest.hexdigest()[:12]  # 没有手改过
    for device, build in (("cpu", ""), ("cuda", "cu132")):
        packages = te.packages_for(manifest, device)
        versions = {p["name"]: p["version"] for p in packages}
        assert len(versions) == len(packages)
        assert versions["torch"].partition("+")[2] == build
        assert {"rfdetr", "anomalib", "onnx"} <= versions.keys() and "av" not in versions
        for p in packages:
            assert te.file_url("official", p["file"]).startswith("https://") and p["size"] > 0
            assert re.fullmatch("[0-9a-f]{64}", p["sha256"])
            assert re.search(r"(win_amd64|-any)\.whl$|\.tar\.gz$", te.file_name(p))


def test_download_goes_on_where_it_stopped(tmp_path: Path, site: dict[str, bytes]) -> None:
    packages = [package("a"), package("b"), package("c")]
    serve(site, *packages)
    done = tmp_path / te.file_name(packages[0])
    done.write_bytes(b"already checked")
    (tmp_path / (te.file_name(packages[1]) + ".part")).write_bytes((b"b 1.0" * 1000)[:1234])
    seen: list[tuple[int, int]] = []
    te.download_all(packages, tmp_path, "official", None, lambda *a: seen.append(a))
    assert sorted(site["ranges"].split()) == [b"0", b"1234"]
    assert done.read_bytes() == b"already checked"
    assert (tmp_path / te.file_name(packages[1])).read_bytes() == b"b 1.0" * 1000
    assert seen[-1] == (15000, 15000)


def test_mirror_without_the_newest_file(tmp_path: Path, site: dict[str, bytes]) -> None:
    packages = [package("a"), package("b")]
    serve(site, *packages)
    site["/cn/aa/a-1.0-py3-none-any.whl"] = site.pop("/aa/a-1.0-py3-none-any.whl")
    te.download_all(packages, tmp_path, "china", None, lambda *a: None)
    assert sorted(p.name for p in tmp_path.iterdir()) == [te.file_name(p) for p in packages]


def test_download_problems(tmp_path: Path, site: dict[str, bytes]) -> None:
    packages = [package("a"), package("b")]
    serve(site, packages[0])
    with pytest.raises(weight_download.DownloadError, match="404"):
        te.download_all(packages, tmp_path, "official", None, lambda *a: None)
    site["/" + packages[1]["file"].partition(":")[2]] = b"x" * 5000
    with pytest.raises(weight_download.ChecksumError, match="b-1.0"):
        te.download_all(packages, tmp_path, "official", None, lambda *a: None)
    assert [p.name for p in tmp_path.iterdir()] == [te.file_name(packages[0])]


class FakeUv:
    """照 uv 的参数改 env/，记下做了什么。"""

    def __init__(self, env: Path) -> None:
        self.env, self.log = env, []
        self.fail = ""

    def info(self, name: str, version: str) -> Path:
        site = "Lib/site-packages" if sys.platform == "win32" else "lib/python3.12/site-packages"
        return self.env / site / f"{name}-{version}.dist-info"

    def __call__(self, command: list[str], env: Any = None) -> int:
        args = command[1:]
        assert "--offline" in args and "--no-config" in args and env == {"PYTHONUTF8": "1"}
        if args[0] == "venv":
            self.log.append("venv")
            te.env_python(self.env).parent.mkdir(parents=True)
            te.env_python(self.env).touch()
            (self.env / "pyvenv.cfg").write_text(f"version_info = {VERSION}\n")
        elif args[1] == "uninstall":
            names = args[4 : args.index("--offline")]
            self.log.append("remove " + " ".join(names))
        else:
            lines = Path(args[args.index("-r") + 1]).read_text(encoding="utf-8").splitlines()
            for line in lines:
                name, _, url = line.partition(" @ file://")
                file = Path(url2pathname(url))
                assert file.is_file()
                self.log.append(file.name)
                if self.fail == name:
                    return 2
                info = self.info(name, file.name.split("-")[1].removesuffix(".tar.gz"))
                info.mkdir(parents=True)
                version = info.name.split("-", 1)[1].removesuffix(".dist-info")
                (info / "METADATA").write_text(f"Name: {name.upper()}\nVersion: {version}\n")
        return 0


def test_install_and_update(
    tmp_path: Path, site: dict[str, bytes], monkeypatch: pytest.MonkeyPatch
) -> None:
    root = tmp_path / "训练 目录"
    root.mkdir()
    uv = FakeUv(root / "env")
    monkeypatch.setattr(te, "_run", uv)
    source = package("freia", file="pypi:aa/freia-1.0.tar.gz")
    first = [package("torch", device="cpu"), source, package("old")]
    second = [package("torch", device="cpu"), source, package("numpy", "2.0")]
    serve(site, *first, *second)
    stages: list[str] = []

    def install(packages: list[dict[str, Any]], python: str = VERSION) -> str:
        monkeypatch.setattr(te, "read_manifest", lambda: {"python": python, "packages": packages})
        uv.log.clear()
        return te.install(
            root=root,
            uv=Path("uv"),
            device="cpu",
            source="official",
            proxy=None,
            on_stage=stages.append,
            on_bytes=lambda *a: None,
        )

    # 装到一半出错：下好的留着，再装一次从头装，但不用重新下载。
    uv.fail = "old"
    with pytest.raises(te.EnvironmentBrokenError, match="uv pip install exited with code 2"):
        install(first)
    assert (root / "installing").exists() and len(list((root / "download").glob("*.whl"))) == 2
    uv.fail = ""
    site["ranges"] = b""
    python = install(first)
    assert root / python == te.env_python(root / "env") and site["ranges"] == b""
    # 只有源码的在最后，这时 setuptools 已经装好了。
    assert uv.log[0] == "venv" and uv.log[-1] == "freia-1.0.tar.gz" and len(uv.log) == 4
    assert stages[-2:] == ["download", "install"]
    # 装好了，试训没通过：再装一次从头装，不用重新下载。
    install(first)
    assert uv.log[0] == "venv" and len(uv.log) == 4 and site["ranges"] == b""
    te.finish(root)
    assert sorted(p.name for p in root.iterdir()) == ["env"]

    # 能用的环境后来坏了（文件让杀毒软件删了），版本看着还对：第一次重装试训不过，再装一次全部重来。
    install(first)
    assert uv.log == [] and site["ranges"] == b""
    install(first)
    assert uv.log[0] == "venv" and len(uv.log) == 4 and site["ranges"] != b""
    te.finish(root)

    # 升级：只装变了的，删掉不要的。
    install(second)
    assert uv.log == ["remove old", "numpy-2.0-py3-none-any.whl"]
    te.finish(root)
    # Python 换了版本就整个重装。
    install(second, "3.12.17")
    assert uv.log[0] == "venv"


INSTALL = {
    "kind": "install",
    "uv": "uv",
    "device": "cuda",
    "source": "china",
    "proxy": "http://10.0.0.1:80",
}


@pytest.mark.parametrize("reachable", [True, False])
def test_worker_install(tmp_path: Path, monkeypatch: pytest.MonkeyPatch, reachable: bool) -> None:
    target = tmp_path / "weights" / "dinov2.safetensors"
    calls: dict[str, Any] = {}

    def fake_install(**kwargs: Any) -> str:
        calls.update(kwargs)
        kwargs["on_stage"]("download")
        kwargs["on_bytes"](5, 10)
        return "env/bin/python"

    def fake_fetch(**kwargs: Any) -> None:
        if not reachable:
            raise weight_download.DownloadError("no route")
        kwargs["target"].touch()

    report = {"versions": {"torch": "2"}, "devices": [], "gpu_error": "no driver"}
    monkeypatch.setattr(worker, "_PROGRESS_INTERVAL_SEC", 0.0)
    monkeypatch.setattr(te, "install", fake_install)
    monkeypatch.setattr(te, "read_manifest", lambda: {"version": "p1"})
    monkeypatch.setattr(te, "verify", lambda *args: calls.update(verify=args) or report)
    # 试训通过了才算装好。
    monkeypatch.setattr(te, "finish", lambda root: calls.update(finished="verify" in calls))
    monkeypatch.setattr(weight_download, "fetch_weights", fake_fetch)
    sent: list[dict[str, Any]] = []
    channel = worker.Channel(lambda data: sent.append(json.loads(data)))
    weights = {"url": "u", "size_bytes": 1, "algorithm": "sha256", "digest": "d"}
    job = {**INSTALL, "dir": str(tmp_path), "weights": {**weights, "target": str(target)}}
    result = worker.install(job, tmp_path / "out", channel)
    assert result == {"python": "env/bin/python", "packages": "p1", **report}
    assert calls["root"] == tmp_path and calls["device"] == "cuda" and calls["source"] == "china"
    # 下不了权重不算没装好，检查时从随机参数开始。
    assert calls["verify"] == (tmp_path, tmp_path / "out", "cuda", target if reachable else None)
    assert calls["finished"] is True
    assert [m["stage"] for m in sent] == ["download", "download", "verify"]
    assert (sent[1]["done_bytes"], sent[1]["total_bytes"]) == (5, 10)


def test_worker_install_with_a_broken_environment(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    def broken(*args: Any) -> None:
        raise te.EnvironmentBrokenError("exit code 1")

    monkeypatch.setattr(te, "install", lambda **kwargs: "env/bin/python")
    monkeypatch.setattr(te, "verify", broken)
    monkeypatch.setattr(te, "finish", lambda root: pytest.fail("not usable"))
    target = tmp_path / "dinov2.safetensors"
    target.touch()
    job = {**INSTALL, "dir": str(tmp_path), "weights": {"target": str(target)}}
    with pytest.raises(te.EnvironmentBrokenError):
        worker.install(job, tmp_path / "out", worker.Channel(lambda data: None))


def test_error_reason() -> None:
    assert worker.describe_error(te.EnvironmentBrokenError("x"))["reason"] == "environment_broken"
