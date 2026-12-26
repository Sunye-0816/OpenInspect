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
    channel.history(epoch=1, loss=float("nan"), val_ap50=0.5)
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


def make_channel() -> tuple[worker.Channel, list[dict[str, Any]]]:
    sent: list[dict[str, Any]] = []
    return worker.Channel(lambda data: sent.append(json.loads(data))), sent


CONVERT = {
    "kind": "convert",
    "name": "零件B",
    "variant": "seg-nano",
    "license": "MIT",
    "source": "旧电脑上训练",
}


@pytest.mark.parametrize("official", [False, True])
def test_convert(tmp_path: Path, monkeypatch: pytest.MonkeyPatch, official: bool) -> None:
    upload = tmp_path / "8c1f4be27a905d36"
    upload.write_bytes(b"checkpoint")
    md5 = {hashlib.md5(b"checkpoint").hexdigest(): "rf-detr-nano.pth"} if official else {}
    exported: list[dict[str, Any]] = []
    monkeypatch.setattr(worker, "official_weight_md5", lambda: md5)
    monkeypatch.setattr(worker, "check_checkpoint_size", lambda checkpoint, variant: None)
    monkeypatch.setattr(worker, "export_rfdetr", lambda **kwargs: exported.append(kwargs))
    out = tmp_path / "out"
    out.mkdir()
    channel, _ = make_channel()
    job = {**CONVERT, "checkpoint": str(upload), "accept_evaluation_only": False}
    if official:
        # 没确认过只用来测试：说清楚是官方权重，什么也不转。
        with pytest.raises(worker.JobError) as caught:
            worker.convert(job, out, channel)
        assert caught.value.reason == "evaluation_only" and exported == []
        job["accept_evaluation_only"] = True
    worker.convert(job, out, channel)
    assert exported == [
        {
            "variant": "seg-nano",
            "out_dir": out,
            "checkpoint": upload if official else out / "checkpoint.pth",
            "license_expr": "MIT",
            "name": "零件B",
            "extra_source": "旧电脑上训练",
            "evaluation_only": official,
        }
    ]
    # 自己的检查点留着，以后接着训练；官方权重不能当起点，不留。
    assert (out / "checkpoint.pth").exists() != official


OPTIONS = {
    "epochs": 50,
    "batch_size": 4,
    "lr": 0.0002,
    "flip": False,
    "val_ratio": 0.25,
    "val_dataset": None,
    "seed": 3,
    "device": "cuda",
}


def checked_dataset(root: Path, name: str, images: int = 8) -> dict[str, str]:
    """检查过的数据集；图片只是空文件，划分时不会打开。"""
    files, coco = root / name / "files", root / name / "coco"
    files.mkdir(parents=True)
    coco.mkdir()
    ids = range(1, images + 1)
    for n in ids:
        (files / f"{n}.png").touch()
    data = {
        "images": [{"id": n, "file_name": f"{n}.png", "width": 20, "height": 10} for n in ids],
        "annotations": [
            {"id": n, "image_id": n, "category_id": 0, "bbox": [1, 1, 5, 5]} for n in ids
        ],
        "categories": [{"id": 0, "name": "孔", "supercategory": "none"}],
    }
    (coco / "annotations.json").write_text(json.dumps(data), encoding="utf-8")
    return {"name": name, "files": str(files), "coco": str(coco)}


def train_job(tmp_path: Path, **changes: Any) -> dict[str, Any]:
    job = {
        "kind": "train",
        "name": "零件A-第2版",
        "task": "detect",
        "variant": "nano",
        "dataset": checked_dataset(tmp_path, "零件A"),
        "val_dataset": None,
        "init": {"weights": "w/dinov2.safetensors"},
        "license": "Apache-2.0",
        "source": None,
        "options": OPTIONS,
    }
    return {**job, **changes}


def test_train_passes_the_options_on(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    calls: list[tuple[Any, Any, Any]] = []
    monkeypatch.setattr(worker, "train_on", lambda *args: calls.append(args))
    channel, _ = make_channel()
    worker.train(train_job(tmp_path), tmp_path / "out", channel)
    checkpoint = tmp_path / "checkpoint.pth"
    checkpoint.touch()
    val = checked_dataset(tmp_path, "验证", images=3)
    changes = {"init": {"checkpoint": str(checkpoint)}, "val_dataset": val, "source": "产线 2"}
    worker.train(train_job(tmp_path / "2", **changes), tmp_path / "out", channel)

    (split, args, _), (split2, args2, _) = calls
    assert split.classes == ["孔"] and (len(split.train), len(split.val)) == (6, 2)
    assert (args.init, args.backbone_weights) == ("dinov2", Path("w/dinov2.safetensors"))
    assert (args.data.name, args.name, args.source) == ("零件A", "零件A-第2版", "")
    assert (args.epochs, args.batch_size, args.lr) == (50, 4, 0.0002)
    assert args.no_flip and args.seed == 3 and args.device == "cuda"
    assert (len(split2.train), len(split2.val)) == (8, 3)
    # 验证图在哪个数据集里：没另外选时就是训练的那个。
    assert split.val_source == ("零件A", split.val[0].path.parent)
    assert split2.val_source == ("验证", split2.val[0].path.parent)
    assert (args2.init, args2.backbone_weights) == (str(checkpoint), None)
    assert args2.source == "产线 2"


def test_train_dfine(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    calls: list[tuple[Any, Any, Any]] = []
    monkeypatch.setattr(worker.train_dfine, "train_on", lambda *args: calls.append(args))
    monkeypatch.setattr(
        worker,
        "train_on",
        lambda *args: pytest.fail("d-fine-* should not call train_rfdetr.train_on"),
    )
    coco = tmp_path / "d-fine-nano-coco.safetensors"
    coco.write_bytes(b"coco")
    channel, _ = make_channel()
    worker.train(
        train_job(tmp_path / "1", variant="d-fine-nano", init={"weights": str(coco)}),
        tmp_path / "out1",
        channel,
    )
    checkpoint = tmp_path / "checkpoint.pth"
    checkpoint.touch()
    worker.train(
        train_job(
            tmp_path / "2",
            variant="d-fine-small",
            init={"checkpoint": str(checkpoint)},
            source="产线 3",
        ),
        tmp_path / "out2",
        channel,
    )

    (split1, args1, hooks1), (split2, args2, _) = calls
    assert isinstance(hooks1, worker._DetectionProgress)
    assert split1.classes == ["孔"] and (len(split1.train), len(split1.val)) == (6, 2)
    assert (args1.variant, args1.init, args1.coco_weights) == ("d-fine-nano", "coco", coco)
    assert not hasattr(args1, "workers") and not hasattr(args1, "backbone_weights")
    assert (args1.epochs, args1.batch_size, args1.lr) == (50, 4, 0.0002)
    assert args1.no_flip and args1.seed == 3 and args1.device == "cuda"
    assert (args2.variant, args2.init, args2.coco_weights) == (
        "d-fine-small",
        str(checkpoint),
        None,
    )
    assert args2.source == "产线 3" and split2.val_source == ("零件A", split2.val[0].path.parent)


def test_train_reports_unusable_data(tmp_path: Path) -> None:
    channel, _ = make_channel()
    job = train_job(tmp_path, variant="seg-nano")
    with pytest.raises(worker.JobError, match="polygon") as caught:
        worker.train(job, tmp_path / "out", channel)
    assert caught.value.reason == "dataset_invalid"


def test_training_progress(monkeypatch: pytest.MonkeyPatch) -> None:
    now = [100.0]
    monkeypatch.setattr(worker.time, "monotonic", lambda: now[0])
    channel, sent = make_channel()
    hooks = worker._DetectionProgress(channel)
    hooks.stage("train")
    for seconds, epoch, fraction in ((5, 1, 0.5), (0.1, 1, 0.6), (45, 2, 0.5)):
        now[0] += seconds
        hooks.training(epoch, 10, fraction)
    hooks.epoch_finished(2, 9.5, None)
    hooks.stage("export")
    assert [m["stage"] for m in sent if m["type"] == "progress"] == ["train"] * 3 + ["export"]
    first, second = sent[1], sent[2]  # 隔得太近的那次没发
    assert (first["epoch"], first["epochs"]) == (1, 10) and "remaining_sec" not in first
    assert second["fraction"] == pytest.approx(0.02 + 0.15 * 0.93)
    assert second["remaining_sec"] == pytest.approx(50.1 * 0.85 / 0.15)
    assert sent[3] == {"type": "history", "epoch": 2, "loss": 9.5}
    assert not hooks.should_stop()
    channel.stop.set()
    assert hooks.should_stop()


def test_train_anomaly(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    calls: list[tuple[tuple[Any, ...], dict[str, Any]]] = []
    monkeypatch.setattr(
        worker.train_dinomaly, "train_on_images", lambda *a, **k: calls.append((a, k))
    )
    files = tmp_path / "零件B"
    for name in ("good/一批/1.png", "good/0.JPG", "good/说明.txt", "defect/9.png"):
        path = files / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.touch()
    options = {
        "max_steps": 40,
        "size": 280,
        "batch_size": 4,
        "val_ratio": 0.3,
        "seed": 1,
        "device": "cpu",
    }
    job = {
        "kind": "train",
        "task": "anomaly",
        "name": "零件B-第1版",
        "variant": "base",
        "dataset": {"name": "零件B", "files": str(files), "coco": "unused"},
        "val_dataset": None,
        "init": {"weights": "w/base.safetensors"},
        "options": options,
        "license": "Apache-2.0",
        "source": None,
    }
    channel, sent = make_channel()
    assert worker.train(job, tmp_path / "out", channel) == {}
    (good, defect, out), named = calls[0]
    assert [p.name for p in good] == ["0.JPG", "1.png"] and [p.name for p in defect] == ["9.png"]
    assert out == tmp_path / "out" and options.items() <= named.items()
    assert (named["encoder"], named["encoder_weights"]) == ("base", Path("w/base.safetensors"))
    assert (named["data_label"], named["name"], named["source"]) == ("零件B", "零件B-第1版", "")

    hooks = named["hooks"]
    hooks.stage("train")
    hooks._progress._start -= 60
    channel._sent -= 1
    hooks.step_finished(10, 40)
    hooks.loss(10, 0.75)
    assert sent[2]["fraction"] == pytest.approx(0.02 + 0.25 * 0.88)
    assert sent[2]["remaining_sec"] == pytest.approx(180, rel=0.05)
    assert sent[3] == {"type": "history", "step": 10, "loss": 0.75}


def test_train_anomaly_patchcore(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    calls: list[tuple[tuple[Any, ...], dict[str, Any]]] = []
    monkeypatch.setattr(
        worker.train_patchcore, "train_on_images", lambda *a, **k: calls.append((a, k))
    )
    monkeypatch.setattr(
        worker.train_dinomaly,
        "train_on_images",
        lambda *a, **k: pytest.fail("patchcore-small should not call train_dinomaly"),
    )
    files = tmp_path / "零件C"
    for name in ("good/2.png", "good/1.png", "defect/bad.png"):
        path = files / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.touch()
    options = {"size": 280, "batch_size": 4, "seed": 2, "device": "cpu"}
    job = {
        "kind": "train",
        "task": "anomaly",
        "name": "零件C-第1版",
        "variant": "patchcore-small",
        "dataset": {"name": "零件C", "files": str(files), "coco": "unused"},
        "val_dataset": None,
        "init": {"weights": "w/small.safetensors"},
        "options": options,
        "license": "Apache-2.0",
        "source": "工位 1",
    }
    channel, sent = make_channel()
    assert worker.train(job, tmp_path / "out", channel) == {}
    assert len(calls) == 1
    (good, defect, out), named = calls[0]
    assert [p.name for p in good] == ["1.png", "2.png"] and [p.name for p in defect] == ["bad.png"]
    assert out == tmp_path / "out" and options.items() <= named.items()
    assert not ({"max_steps", "val_ratio", "encoder"} & named.keys())
    assert named["encoder_weights"] == Path("w/small.safetensors")
    assert (named["data_label"], named["name"], named["source"]) == (
        "零件C",
        "零件C-第1版",
        "工位 1",
    )
    named["hooks"].stage("train")
    channel._sent -= 1
    named["hooks"].step_finished(1, 2)
    assert sent[-1]["stage"] == "train" and sent[-1]["fraction"] == pytest.approx(0.02 + 0.5 * 0.88)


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
        "for mod in ('rfdetr', 'anomalib', 'transformers', 'albumentations', 'safetensors',"
        " 'torch', 'numpy', 'cv2', 'PIL', 'onnx', 'onnxruntime'):\n"
        "    sys.modules[mod] = None\n"
        "import oi_tools.worker\n"
    )
    subprocess.run([sys.executable, "-c", code], check=True)
