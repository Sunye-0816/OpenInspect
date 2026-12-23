# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""oi_tools.worker 和 weight_download 的测试：起真的子进程，从本机的 HTTP 服务下载。"""
from __future__ import annotations

import errno
import hashlib
import json
import subprocess
import sys
import threading
from collections.abc import Iterator
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

import pytest

from oi_tools import weight_download as wd
from oi_tools import worker

CONTENT = bytes(range(256)) * 20_000  # 约 5 MB

# 顶掉 TASKS 里的一种任务，再照正常的办法起。
FAKE = """
import os, sys, time
from oi_tools import worker
def task(job, out, channel):
    print("一行打印")
    os.write(1, b"C code\\n")
    assert sys.stdin.read() == ""
    channel.progress("train", epoch=1, epochs=None)
    channel.history(1, loss=float("nan"), val_ap50=0.5)
    if not channel.stop.wait(20):
        raise RuntimeError("no stop")
    return {"名字": "\\udc80"}
worker.TASKS["check_dataset"] = task
sys.exit(worker.main())
"""


def write_job(tmp_path: Path, **fields: Any) -> Path:
    (tmp_path / "out").mkdir(exist_ok=True)
    path = tmp_path / "worker.json"
    job = {"format": worker.JOB_FORMAT, "version": 1, "out": str(tmp_path / "out"), **fields}
    path.write_text(json.dumps(job), encoding="utf-8")
    return path


def start(job: Path, *how: str) -> subprocess.Popen[bytes]:
    command = [sys.executable, "-X", "utf8", "-u", *(how or ("-m", "oi_tools.worker")), str(job)]
    return subprocess.Popen(
        command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )


def run(job: Path) -> tuple[int, list[dict[str, Any]], str]:
    """等它做完；标准输入一直开着，和服务一样。"""
    process = start(job)
    assert process.stdout is not None and process.stderr is not None
    lines = [json.loads(line) for line in process.stdout.read().splitlines()]
    return process.wait(30), lines, process.stderr.read().decode()


def test_only_the_worker_writes_to_stdout(tmp_path: Path) -> None:
    process = start(write_job(tmp_path, kind="check_dataset"), "-c", FAKE)
    assert process.stdin is not None and process.stdout is not None and process.stderr is not None
    first = [json.loads(process.stdout.readline()) for _ in range(2)]
    assert first == [
        {"type": "progress", "stage": "train", "epoch": 1},
        {"type": "history", "epoch": 1, "loss": None, "val_ap50": 0.5},
    ]
    process.stdin.write(b"stop\n")
    process.stdin.flush()
    rest = process.stdout.read().splitlines()
    assert [json.loads(line) for line in rest] == [{"type": "result", "result": {"名字": "?"}}]
    assert process.wait(30) == 0
    log = process.stderr.read().decode()
    assert "一行打印" in log and "C code" in log


def test_exits_when_the_service_is_gone(tmp_path: Path) -> None:
    process = start(write_job(tmp_path, kind="check_dataset"), "-c", FAKE)
    assert process.stdin is not None and process.stdout is not None
    process.stdout.readline()
    process.stdin.close()
    assert process.wait(30) == worker.EXIT_ORPHANED


def test_check_dataset_job(tmp_path: Path) -> None:
    files = tmp_path / "数据集" / "files"
    files.mkdir(parents=True)
    dataset = {"name": "零件A", "kind": "labeled", "files": str(files)}
    code, lines, _ = run(write_job(tmp_path, kind="check_dataset", dataset=dataset))
    assert code == 0 and lines[0] == {"type": "progress", "stage": "verify"}
    assert lines[-1]["result"]["problems"][0]["code"] == "no_labels"


@pytest.mark.parametrize("change", [{"version": 2}, {"kind": "以后加的"}])
def test_job_of_another_version(tmp_path: Path, change: dict[str, Any]) -> None:
    code, lines, log = run(write_job(tmp_path, **{"kind": "check_dataset", **change}))
    assert code == worker.EXIT_FAILED
    assert [line["type"] for line in lines] == ["error"]
    assert lines[0]["reason"] == "environment_broken" and lines[0]["code"] == "Internal"
    assert "Traceback" in log


@pytest.mark.parametrize(
    ("error", "reason"),
    [
        (RuntimeError("CUDA out of memory. Tried to allocate 2 GiB"), "out_of_memory"),
        (RuntimeError("DefaultCPUAllocator: not enough memory"), "out_of_memory"),
        (MemoryError(), "out_of_memory"),
        (OSError(errno.ENOSPC, "No space left on device"), "disk_full"),
        (ModuleNotFoundError("No module named 'torch'"), "environment_broken"),
        (wd.DownloadError("x"), "download_failed"),
        (wd.ChecksumError("x"), "checksum_mismatch"),
        (ValueError("x"), None),
        (PermissionError(errno.EACCES, "x"), None),
    ],
)
def test_reasons(error: Exception, reason: str | None) -> None:
    described = worker.describe_error(error)
    assert described.get("reason") == reason
    assert described["message"]


class _Server(ThreadingHTTPServer):
    ranges: list[str | None]
    cut_after: int | None  # 第一次只给这么多字节就断


class _Handler(BaseHTTPRequestHandler):
    server: _Server

    def do_GET(self) -> None:
        if self.path != "/a/model.bin":
            self.send_error(404)
            return
        wanted = self.headers.get("Range")
        self.server.ranges.append(wanted)
        begin = 0 if wanted is None else int(wanted.removeprefix("bytes=").rstrip("-"))
        body = CONTENT[begin:]
        self.send_response(200 if wanted is None else 206)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        cut, self.server.cut_after = self.server.cut_after, None
        self.wfile.write(body[:cut])

    def log_message(self, format: str, *args: Any) -> None:
        pass


@pytest.fixture
def server(monkeypatch: pytest.MonkeyPatch) -> Iterator[_Server]:
    for name in ("http_proxy", "HTTP_PROXY"):  # 有的开发机设了代理，本机的地址也走它
        monkeypatch.delenv(name, raising=False)
    with _Server(("127.0.0.1", 0), _Handler) as httpd:
        httpd.ranges, httpd.cut_after = [], None
        threading.Thread(target=httpd.serve_forever, daemon=True).start()
        yield httpd
        httpd.shutdown()


def url_of(server: _Server, path: str = "/a/model.bin") -> str:
    return f"http://127.0.0.1:{server.server_port}{path}"


def weights(url: str, digest: str | None = None) -> dict[str, Any]:
    return {
        "url": url,
        "file": "dinov2.safetensors",
        "size_bytes": None,
        "algorithm": "sha256",
        "digest": digest or hashlib.sha256(CONTENT).hexdigest(),
    }


def test_fetch_weights_job(tmp_path: Path, server: _Server) -> None:
    code, lines, _ = run(write_job(tmp_path, kind="fetch_weights", weights=weights(url_of(server))))
    assert code == 0
    assert [line.get("stage") for line in lines][0] == "download"
    assert lines[-2:] == [{"type": "progress", "stage": "verify"}, {"type": "result", "result": {}}]
    assert [p.name for p in (tmp_path / "out").iterdir()] == ["dinov2.safetensors"]
    assert (tmp_path / "out" / "dinov2.safetensors").read_bytes() == CONTENT


def test_uploaded_weights_are_checked(tmp_path: Path) -> None:
    upload = tmp_path / "upload.bin"
    upload.write_bytes(CONTENT)
    job = {"kind": "fetch_weights", "upload": str(upload)}
    code, _, _ = run(write_job(tmp_path, **job, weights=weights("http://127.0.0.1:9/")))
    assert code == 0 and upload.exists()
    assert (tmp_path / "out" / "dinov2.safetensors").read_bytes() == CONTENT

    (tmp_path / "out" / "dinov2.safetensors").unlink()
    code, lines, _ = run(write_job(tmp_path, **job, weights=weights("x", "0" * 64)))
    assert code == worker.EXIT_FAILED and lines[-1]["reason"] == "checksum_mismatch"
    assert list((tmp_path / "out").iterdir()) == []


def fetch(target: Path, url: str, **more: Any) -> list[tuple[int, int | None]]:
    seen: list[tuple[int, int | None]] = []
    spec = {k: v for k, v in weights(url).items() if k not in ("url", "file")}
    wd.fetch_weights(
        url=url,
        target=target,
        on_bytes=lambda done, total: seen.append((done, total)),
        on_verify=lambda: None,
        **{**spec, **more},
    )
    return seen


def test_download_resumes(tmp_path: Path, server: _Server, monkeypatch: pytest.MonkeyPatch) -> None:
    waited: list[float] = []
    monkeypatch.setattr(wd.time, "sleep", waited.append)
    server.cut_after = 2_000_000
    seen = fetch(tmp_path / "m.bin", url_of(server))
    assert server.ranges == [None, "bytes=2000000-"] and len(waited) == 1
    assert seen[-1] == (len(CONTENT), len(CONTENT))
    assert (tmp_path / "m.bin").read_bytes() == CONTENT


def test_download_failures(
    tmp_path: Path, server: _Server, monkeypatch: pytest.MonkeyPatch
) -> None:
    waited: list[float] = []
    monkeypatch.setattr(wd.time, "sleep", waited.append)
    with pytest.raises(wd.DownloadError, match="404"):
        fetch(tmp_path / "m.bin", url_of(server, "/none"))
    assert waited == []  # 地址不对，不用再试
    with pytest.raises(wd.ChecksumError):
        fetch(tmp_path / "m.bin", url_of(server), digest="0" * 64)
    assert list(tmp_path.iterdir()) == []
    port = server.server_port
    server.shutdown()
    server.server_close()
    with pytest.raises(wd.DownloadError):
        fetch(tmp_path / "m.bin", f"http://127.0.0.1:{port}/a/model.bin")
    assert len(waited) == wd.ATTEMPTS - 1


def test_china_mirror() -> None:
    url = "https://huggingface.co/facebook/dinov2-small/resolve/main/model.safetensors"
    mirror = "https://hf-mirror.com/facebook/dinov2-small/resolve/main/model.safetensors"
    assert wd.download_urls(url, "china") == [mirror, url]
    assert wd.download_urls(url, "official") == wd.download_urls(url, None) == [url]
    other = "https://repo.roboflow.com/rfdetr/a.pth"
    assert wd.download_urls(other, "china") == [other]


def test_import_without_optional_dependencies() -> None:
    code = (
        "import sys\n"
        "for mod in ('rfdetr', 'torch', 'numpy', 'cv2', 'PIL', 'onnx', 'onnxruntime'):\n"
        "    sys.modules[mod] = None\n"
        "import oi_tools.worker\n"
    )
    subprocess.run([sys.executable, "-c", code], check=True)
