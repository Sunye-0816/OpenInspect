# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""检测服务（oi_station）起的训练程序：读一个任务文件，做一件事，边做边报进度。

    python -I -X utf8 -u -m oi_tools.worker <任务文件>

任务文件和输出的格式见 apps/oi_station/training_jobs.h 的开头。标准输出一行一条 JSON，只有这里写；
别的库往标准输出打的东西全部改到标准错误，进日志。标准输入收到一行 stop 时提前结束训练，断了
（服务没了）就马上退出。
"""
from __future__ import annotations

import argparse
import errno
import json
import math
import os
import shutil
import sys
import threading
import time
import traceback
from collections.abc import Callable, Mapping, Sequence
from pathlib import Path
from typing import Any

from oi_tools import (
    anomaly_common,
    dataset_check,
    train_dfine,
    train_dinomaly,
    train_patchcore,
    training_env,
    weight_download,
)
from oi_tools.detection_data import DetectionDataset, load_coco
from oi_tools.export_rfdetr import (
    UnsafeCheckpointError,
    WrongVariantError,
    check_checkpoint_size,
    export_rfdetr,
    task_for_variant,
)
from oi_tools.rfdetr_init import file_digest, official_weight_md5
from oi_tools.train_rfdetr import TrainingHooks, split_dataset, train_on, validate_args

JOB_FORMAT = "openinspect.training_job"
JOB_VERSION = 1
EXIT_FAILED = 1
EXIT_ORPHANED = 9  # 标准输入断了

_PROGRESS_INTERVAL_SEC = 0.5
# 磁盘满了；配额用完的 EDQUOT 不是每个系统都有。
_DISK_FULL = (errno.ENOSPC, getattr(errno, "EDQUOT", errno.ENOSPC))
# Windows 上磁盘满了是这两个错误码（ERROR_HANDLE_DISK_FULL、ERROR_DISK_FULL），errno 不一定对得上。
_WINDOWS_DISK_FULL = (39, 112)


class JobError(RuntimeError):
    """知道原因的失败。reason 见 docs/api/service-api.md 3.22 的 error。"""

    def __init__(self, reason: str, message: str) -> None:
        super().__init__(message)
        self.reason = reason


class Channel:
    """和服务说话的通道：往外报进度，从里收“提前结束”。"""

    def __init__(self, write: Callable[[bytes], object]) -> None:
        self._write = write
        self._lock = threading.Lock()
        self._sent = 0.0
        self.stop = threading.Event()  # 要提前结束

    def send(self, message: Mapping[str, Any]) -> None:
        line = json.dumps(_finite(message), ensure_ascii=False, allow_nan=False) + "\n"
        with self._lock:
            self._write(line.encode("utf-8", "replace"))

    def progress(self, stage: str, **values: float | int | None) -> None:
        """现在哪一步、做到哪了；不知道的（None）不写。"""
        self._sent = time.monotonic()
        self.send({"type": "progress", "stage": stage, **_known(values)})

    def frequent_progress(self, stage: str, **values: float | int | None) -> None:
        """同 progress，给每张图、每块数据都报一次的地方用：太密的不发。"""
        if time.monotonic() - self._sent >= _PROGRESS_INTERVAL_SEC:
            self.progress(stage, **values)

    def history(self, **values: float | int | None) -> None:
        """曲线上的一个点：第几轮（epoch）或第几步（step），和到那时的结果。"""
        self.send({"type": "history", **_known(values)})


def _known(values: Mapping[str, float | int | None]) -> dict[str, float | int]:
    return {k: v for k, v in values.items() if v is not None}


def _finite(value: Any) -> Any:
    """JSON 里没有 NaN 和无穷大（训练发散时的损失），写成 null。"""
    if isinstance(value, float) and not math.isfinite(value):
        return None
    if isinstance(value, Mapping):
        return {k: _finite(v) for k, v in value.items()}
    if isinstance(value, (list, tuple)):
        return [_finite(v) for v in value]
    return value


def take_stdio() -> tuple[int, int]:
    """把标准输入、输出换成只有这里知道的两个文件描述符，返回它们。

    之后别的代码（包括 C 库和读图的子进程）往标准输出写的都进日志，读标准输入读到空的。Windows 上还
    非换不可：有线程在等标准输入时，继承了同一个管道的子进程一启动就卡住。
    """
    sys.stdout.flush()
    stdin, stdout = os.dup(0), os.dup(1)
    null = os.open(os.devnull, os.O_RDONLY)
    os.dup2(null, 0)
    os.close(null)
    os.dup2(2, 1)
    return stdin, stdout


def _listen(fd: int, stop: threading.Event) -> None:
    """等服务说话。直接读文件描述符：用 sys.stdin 时，Linux 上 fork 出来的子进程会卡在它的锁上。"""
    pending = b""
    while True:
        try:
            chunk = os.read(fd, 4096)
        except OSError:
            chunk = b""
        if not chunk:
            os._exit(EXIT_ORPHANED)
        *lines, pending = (pending + chunk).split(b"\n")
        if any(line.strip() == b"stop" for line in lines):
            stop.set()


def write_all(fd: int, data: bytes) -> None:
    while data:
        data = data[os.write(fd, data) :]


def describe_error(exc: BaseException) -> dict[str, Any]:
    """异常怎么告诉服务：认得出原因的带 reason，界面据此写中文的说明。"""
    reason = None
    if isinstance(exc, JobError):
        reason = exc.reason
    elif isinstance(exc, weight_download.DownloadError):
        reason = "download_failed"
    elif isinstance(exc, weight_download.ChecksumError):
        reason = "checksum_mismatch"
    elif isinstance(exc, training_env.EnvironmentBrokenError):
        reason = "environment_broken"
    elif isinstance(exc, UnsafeCheckpointError):
        reason = "unsafe_checkpoint"
    elif isinstance(exc, WrongVariantError):
        reason = "wrong_variant"
    elif _is_out_of_memory(exc):
        reason = "out_of_memory"
    elif _is_disk_full(exc):
        reason = "disk_full"
    elif isinstance(exc, ImportError):
        reason = "environment_broken"
    error = {"code": "Internal", "message": str(exc) or type(exc).__name__}
    return error if reason is None else {**error, "reason": reason}


def _is_out_of_memory(exc: BaseException) -> bool:
    # torch 的 OutOfMemoryError 是 RuntimeError 的子类；CPU、苹果显卡上只是一般的 RuntimeError。
    text = str(exc).lower()
    return isinstance(exc, MemoryError) or (
        isinstance(exc, RuntimeError)
        and ("out of memory" in text or "not enough memory" in text)
    )


def _is_disk_full(exc: BaseException) -> bool:
    return isinstance(exc, OSError) and (
        exc.errno in _DISK_FULL
        or getattr(exc, "winerror", None) in _WINDOWS_DISK_FULL
    )


def check_dataset(job: Mapping[str, Any], out: Path, channel: Channel) -> dict[str, Any]:
    dataset = job["dataset"]
    files = Path(dataset["files"])
    channel.progress("verify")

    def on_image(done: int, total: int) -> None:
        channel.frequent_progress("verify", fraction=done / total)

    if dataset["kind"] == "good_defect":
        return dataset_check.check_good_defect(files, on_image)
    return dataset_check.check_labeled(files, out / "coco", on_image)


def fetch_weights(job: Mapping[str, Any], out: Path, channel: Channel) -> dict[str, Any]:
    weights = job["weights"]
    start = time.monotonic()
    channel.progress("download" if job.get("upload") is None else "verify")

    def on_bytes(done: int, total: int | None) -> None:
        elapsed = time.monotonic() - start
        channel.frequent_progress(
            "download",
            done_bytes=done,
            total_bytes=total,
            fraction=done / total if total else None,
            remaining_sec=elapsed * (total - done) / done if total and elapsed > 2 else None,
        )

    upload = job.get("upload")
    weight_download.fetch_weights(
        url=weights["url"],
        target=out / weights["file"],
        size_bytes=weights["size_bytes"],
        algorithm=weights["algorithm"],
        digest=weights["digest"],
        source=job.get("source"),
        proxy=job.get("proxy"),
        upload=None if upload is None else Path(upload),
        on_bytes=on_bytes,
        on_verify=lambda: channel.progress("verify"),
    )
    return {}


def install(job: Mapping[str, Any], out: Path, channel: Channel) -> dict[str, Any]:
    """装训练环境。由 uv 带起来的 Python 运行，别的任务都用这里装好的。"""
    root, device = Path(job["dir"]), job["device"]
    source, proxy = job["source"], job["proxy"]
    start = time.monotonic()
    already = None  # 上次下好的不算进速度

    def on_bytes(done: int, total: int) -> None:
        nonlocal already
        elapsed = time.monotonic() - start
        if already is None:
            already = done
        received = done - already
        known = elapsed > 10 and received > 0
        channel.frequent_progress(
            "download",
            done_bytes=done,
            total_bytes=total,
            fraction=0.8 * done / total,
            remaining_sec=(total - done) * elapsed / received if known else None,
        )

    python = training_env.install(
        root=root,
        uv=Path(job["uv"]),
        device=device,
        source=source,
        proxy=proxy,
        on_stage=lambda stage: channel.progress(stage, fraction=0.8 if stage == "install" else 0.0),
        on_bytes=on_bytes,
    )
    weights: Path | None = Path(job["weights"]["target"])
    channel.progress("verify", fraction=0.9)
    try:
        _install_weights(job["weights"], source, proxy)
    except (weight_download.DownloadError, weight_download.ChecksumError) as exc:
        # 连不上放权重的网站不算装坏了，“权重”那里能再下，也能从文件导入。
        print(f"the initial weights were not downloaded: {exc}", file=sys.stderr)
        weights = None
    report = training_env.verify(root, out, device, weights)
    training_env.finish(root)
    return {"python": python, "packages": training_env.read_manifest()["version"], **report}


def _install_weights(weights: Mapping[str, Any], source: str, proxy: str | None) -> None:
    target = Path(weights["target"])
    if target.exists():
        return
    target.parent.mkdir(exist_ok=True)
    weight_download.fetch_weights(
        url=weights["url"],
        target=target,
        size_bytes=weights["size_bytes"],
        algorithm=weights["algorithm"],
        digest=weights["digest"],
        source=source,
        proxy=proxy,
        on_bytes=lambda done, total: None,
        on_verify=lambda: None,
    )


def convert(job: Mapping[str, Any], out: Path, channel: Channel) -> dict[str, Any]:
    checkpoint = Path(job["checkpoint"])
    channel.progress("prepare")
    official = file_digest(checkpoint, "md5") in official_weight_md5()
    if official and not job["accept_evaluation_only"]:
        raise JobError("evaluation_only", "this file holds official RF-DETR weights")
    if not official:
        # 自己训练的检查点留在模型旁边，以后能接着训练。
        checkpoint = Path(shutil.copyfile(checkpoint, out / "checkpoint.pth"))
    check_checkpoint_size(checkpoint, job["variant"])
    channel.progress("export")
    export_rfdetr(
        variant=job["variant"],
        out_dir=out,
        checkpoint=checkpoint,
        license_expr=job["license"],
        name=job["name"],
        extra_source=job["source"] or "",
        evaluation_only=official,
    )
    return {}


class _StageProgress:
    """把训练的进展报给服务。整个任务的进度按时间估：几乎都花在训练上，其余几步算很小的一块。"""

    def __init__(self, channel: Channel, fractions: Mapping[str, float], trained: float) -> None:
        self._channel = channel
        self._fractions = fractions  # 每一步开始时算做完了多少
        self._trained = trained  # 训练完时算做完了多少
        self._start = 0.0

    def stage(self, name: str) -> None:
        self._start = time.monotonic()
        self._channel.progress(name, fraction=self._fractions[name])

    def trained(self, done: float, **values: int) -> None:
        """训练这一步做完了多少（0~1）。"""
        elapsed = time.monotonic() - self._start
        begin = self._fractions["train"]
        self._channel.frequent_progress(
            "train",
            **values,
            fraction=begin + done * (self._trained - begin),
            # 第一批图要等读图的进程起来，刚开始算不准。
            remaining_sec=elapsed * (1 - done) / done if elapsed > 30 else None,
        )


class _DetectionProgress(TrainingHooks):
    def __init__(self, channel: Channel) -> None:
        self._channel = channel
        fractions = {"prepare": 0.0, "train": 0.02, "export": 0.95, "evaluate": 0.98}
        self._progress = _StageProgress(channel, fractions, trained=0.95)

    def stage(self, name: str) -> None:
        self._progress.stage(name)

    def training(self, epoch: int, epochs: int, fraction: float) -> None:
        self._progress.trained((epoch - 1 + fraction) / epochs, epoch=epoch, epochs=epochs)

    def epoch_finished(self, epoch: int, loss: float | None, val_ap50: float | None) -> None:
        self._channel.history(epoch=epoch, loss=loss, val_ap50=val_ap50)
        print(f"epoch {epoch}: loss {loss}, validation AP50 {val_ap50}")

    def should_stop(self) -> bool:
        return self._channel.stop.is_set()


class _AnomalyProgress(anomaly_common.StepHooks):
    def __init__(self, channel: Channel) -> None:
        self._channel = channel
        fractions = {"train": 0.02, "evaluate": 0.9, "export": 0.95}
        self._progress = _StageProgress(channel, fractions, trained=0.9)

    def stage(self, name: str) -> None:
        self._progress.stage(name)

    def step_finished(self, step: int, max_steps: int) -> None:
        self._progress.trained(step / max_steps)

    def loss(self, step: int, value: float) -> None:
        self._channel.history(step=step, loss=value)
        print(f"step {step}: loss {value}")


def _load_checked(dataset: Mapping[str, Any]) -> DetectionDataset:
    """读检查数据集时存的那份标注。"""
    return load_coco(Path(dataset["coco"]) / dataset_check.COCO_FILE, Path(dataset["files"]))


def train(job: Mapping[str, Any], out: Path, channel: Channel) -> dict[str, Any]:
    channel.progress("prepare")
    if job["task"] == "anomaly":
        _train_anomaly(job, out, channel)
    else:
        _train_detection(job, out, channel)
    return {}


def _train_anomaly(job: Mapping[str, Any], out: Path, channel: Channel) -> None:
    """只用良品图训练；有缺陷图时只用来定阈值和算结果。"""
    options, dataset = job["options"], job["dataset"]
    files = Path(dataset["files"])
    good = dataset_check.image_files(files / "good")
    defect = dataset_check.image_files(files / "defect")
    common: dict[str, Any] = {
        "data_label": dataset["name"],
        "size": options["size"],
        "batch_size": options["batch_size"],
        "seed": options["seed"],
        "name": job["name"],
        "license_expr": job["license"],
        "source": job["source"] or "",
        "device": options["device"],
        "encoder_weights": Path(job["init"]["weights"]),
        "hooks": _AnomalyProgress(channel),
    }
    if job["variant"] == "patchcore-small":
        train_patchcore.train_on_images(good, defect, out, **common)
        return
    train_dinomaly.train_on_images(
        good,
        defect,
        out,
        encoder=job["variant"],
        max_steps=options["max_steps"],
        val_ratio=options["val_ratio"],
        **common,
    )


def _train_detection(job: Mapping[str, Any], out: Path, channel: Channel) -> None:
    options, init, val_dataset = job["options"], job["init"], job["val_dataset"]
    from_weights = "weights" in init
    is_dfine = job["variant"].startswith("d-fine-")
    common: dict[str, Any] = {
        "data": Path(job["dataset"]["name"]),
        "variant": job["variant"],
        "out": out,
        "epochs": options["epochs"],
        "batch_size": options["batch_size"],
        "lr": options["lr"],
        "no_flip": not options["flip"],
        "val_ratio": options["val_ratio"],
        "seed": options["seed"],
        "device": options["device"],
        "name": job["name"],
        "license_expr": job["license"],
        "source": job["source"] or "",
    }
    if is_dfine:
        args = argparse.Namespace(
            **common,
            init="coco" if from_weights else init["checkpoint"],
            coco_weights=Path(init["weights"]) if from_weights else None,
        )
        train_dfine.validate_args(args)
    else:
        args = argparse.Namespace(
            **common,
            init="dinov2" if from_weights else init["checkpoint"],
            backbone_weights=Path(init["weights"]) if from_weights else None,
            workers=2,
        )
        validate_args(args)
    try:
        split = split_dataset(
            _load_checked(job["dataset"]),
            None if val_dataset is None else _load_checked(val_dataset),
            args.val_ratio,
            args.seed,
            need_polygons=not is_dfine and task_for_variant(args.variant) == "segment",
        )
    except ValueError as exc:
        raise JobError("dataset_invalid", str(exc)) from exc
    source = job["dataset"] if val_dataset is None else val_dataset
    split = split._replace(val_source=(source["name"], Path(source["files"])))
    hooks = _DetectionProgress(channel)
    if is_dfine:
        train_dfine.train_on(split, args, hooks)
    else:
        train_on(split, args, hooks)


def prelabel(job: Mapping[str, Any], out: Path, channel: Channel) -> dict[str, Any]:
    # annotator.py 用这个文件里的东西，所以到用的时候才导入。
    from oi_tools import prelabel as prelabeling
    from oi_tools.sam_models import load_model

    channel.progress("prepare")
    model = load_model(job["model"], Path(job["weights"]), "auto")
    start = time.monotonic()
    channel.progress("label", fraction=0.0)

    def on_image(done: int, total: int) -> None:
        elapsed = time.monotonic() - start
        channel.frequent_progress(
            "label", fraction=done / total, remaining_sec=elapsed * (total - done) / done
        )

    return prelabeling.prelabel(
        model,
        files=Path(job["files"]),
        images=job["images"],
        prompts=job["prompts"],
        threshold=job["threshold"],
        out=out,
        on_image=on_image,
    )


Task = Callable[[Mapping[str, Any], Path, Channel], dict[str, Any]]
TASKS: dict[str, Task] = {
    "check_dataset": check_dataset,
    "fetch_weights": fetch_weights,
    "install": install,
    "convert": convert,
    "train": train,
    "prelabel": prelabel,
}


def read_job(path: Path) -> dict[str, Any]:
    job = json.loads(path.read_text(encoding="utf-8"))
    if job.get("format") != JOB_FORMAT or job.get("version") != JOB_VERSION:
        # 软件升级了，训练环境还是旧的。
        raise JobError(
            "environment_broken",
            f"expected a job file of {JOB_FORMAT} version {JOB_VERSION}, "
            f"got {job.get('format')!r} version {job.get('version')!r}",
        )
    if job.get("kind") not in TASKS:
        raise JobError("environment_broken", f"unknown job kind {job.get('kind')!r}")
    return job


def run(job_file: Path, channel: Channel) -> int:
    try:
        job = read_job(job_file)
        result = TASKS[job["kind"]](job, Path(job["out"]), channel)
    except Exception as exc:
        traceback.print_exc()
        channel.send({"type": "error", **describe_error(exc)})
        return EXIT_FAILED
    channel.send({"type": "result", "result": result})
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    arguments = sys.argv[1:] if argv is None else argv
    if len(arguments) != 1:
        print("usage: python -m oi_tools.worker <job file>", file=sys.stderr)
        return 2
    os.environ["TERM"] = "dumb"  # rfdetr 打印的表格不要带颜色代码，日志是给人看的
    stdin, stdout = take_stdio()
    channel = Channel(lambda data: write_all(stdout, data))
    threading.Thread(target=_listen, args=(stdin, channel.stop), daemon=True).start()
    return run(Path(arguments[0]), channel)


if __name__ == "__main__":
    raise SystemExit(main())
