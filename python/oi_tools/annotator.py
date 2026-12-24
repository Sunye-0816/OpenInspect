# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""标注助手：检测服务（oi_station）起的程序，读一次权重，之后一直等着，点一下出一个轮廓。

    python -I -X utf8 -u -m oi_tools.annotator <任务文件>

任务文件：

    {"format": "openinspect.annotator", "version": 1,
     "model": "sam2.1-tiny", "weights": "<文件>", "device": "auto"}

标准输入、输出都是一行一条 JSON：

- 起来以后发 {"type": "ready", "device": "cuda", "can_find": false}；起不来发
  {"type": "error", "code", "reason", "message"}（同 worker.py），然后退出。
- 收 {"id": 7, "method": "segment", "image": "<文件>", "region": null, ...}，按顺序做。做完一个发
  {"type": "reply", "id": 7, "result": {...}}，做不了发 {"type": "reply", "id": 7, "error": {...}}。
  method 是 segment、find、prepare，参数和结果见 docs/api/service-api.md 3.24。
- 标准输入断了（服务没了、要关掉它）就马上退出。
"""
from __future__ import annotations

import gc
import json
import os
import queue
import sys
import threading
import traceback
from collections import OrderedDict
from collections.abc import Callable, Mapping, Sequence
from pathlib import Path
from typing import Any, Protocol

from oi_tools.outline import polygons
from oi_tools.worker import (
    EXIT_FAILED,
    EXIT_ORPHANED,
    Channel,
    JobError,
    describe_error,
    take_stdio,
    write_all,
)

FORMAT = "openinspect.annotator"
VERSION = 1
_KEEP_IMAGES = 3  # 解开的图留几张
_BILINEAR = 2  # PIL.Image.Resampling.BILINEAR

Region = tuple[int, int, int, int]  # 左、上、右、下，原图的像素


class Model(Protocol):
    """sam_models.py 里的模型。坐标按看的那一块归一到 0~1。"""

    device: str
    can_find: bool
    input_size: int
    keep: int  # 特征留几份

    def encode(self, image: Any) -> Any: ...
    def segment(self, features: Any, points: Any, box: Any) -> Any: ...
    def find(
        self, features: Any, boxes: Any, exclude: Any, text: Any, threshold: float
    ) -> list[Any]: ...


def read_image(path: Path) -> Any:
    """读一张图，转正，变成 RGB。16 位的灰度图取高 8 位，和界面上看到的一样。"""
    from PIL import Image, ImageOps

    try:
        with Image.open(path) as image:
            image.load()
            upright = ImageOps.exif_transpose(image)
    except Exception as exc:  # 坏图什么异常都可能有
        raise JobError("bad_image", f"{path.name}: cannot read the image ({exc})") from exc
    if upright.mode.startswith("I"):
        upright = upright.point(lambda v: v * (1 / 256)).convert("L")
    return upright.convert("RGB")


class _Recent:
    """留着最近用过的几样东西。"""

    def __init__(self, keep: int) -> None:
        self._keep = keep
        self._items: OrderedDict[Any, Any] = OrderedDict()

    def get(self, key: Any, make: Callable[[], Any]) -> Any:
        if key not in self._items:
            while len(self._items) >= self._keep:
                self._items.popitem(last=False)
            self._items[key] = make()
        self._items.move_to_end(key)
        return self._items[key]

    def clear(self) -> None:
        self._items.clear()


class Annotator:
    """做一个请求。同一张图的同一块只算一次特征，之后每点一下都很快。"""

    def __init__(self, model: Model, read: Callable[[Path], Any]) -> None:
        self._model = model
        self._read = read
        self._images = _Recent(_KEEP_IMAGES)
        self._features = _Recent(model.keep)

    def handle(self, request: Mapping[str, Any]) -> dict[str, Any]:
        methods = {"segment": self._segment, "find": self._find, "prepare": self._prepare}
        if request["method"] not in methods:
            raise JobError("environment_broken", f"unknown method {request['method']!r}")
        try:
            return methods[request["method"]](request)
        except Exception as exc:
            if describe_error(exc).get("reason") != "out_of_memory":
                raise
        # 显存不够：把留着的都放掉再试一次。异常里还拿着张量，要等它放掉才行，所以不写在 except 里。
        self._images.clear()
        self._features.clear()
        _free_memory()
        return methods[request["method"]](request)

    def _open(self, request: Mapping[str, Any]) -> tuple[Any, Region]:
        """这个请求看的那一块的特征，和它在原图的哪里。"""
        path = Path(request["image"])
        try:
            stat = path.stat()
        except OSError as exc:
            raise JobError("bad_image", f"{path.name}: {exc}") from exc
        version = (str(path), stat.st_mtime_ns, stat.st_size)
        image = self._images.get(version, lambda: self._read(path))
        region = _region(request.get("region"), image.size)
        side = (self._model.input_size, self._model.input_size)
        features = self._features.get(
            (version, region),
            lambda: self._model.encode(image.resize(side, resample=_BILINEAR, box=region)),
        )
        return features, region

    def _prepare(self, request: Mapping[str, Any]) -> dict[str, Any]:
        self._open(request)
        return {}

    def _segment(self, request: Mapping[str, Any]) -> dict[str, Any]:
        features, region = self._open(request)
        points = [(*_relative(region, x, y), wanted == 1) for x, y, wanted in request["points"]]
        box = request.get("box")
        mask = self._model.segment(features, points, box and _relative_box(region, box))
        return {"object": _object(mask, region)}

    def _find(self, request: Mapping[str, Any]) -> dict[str, Any]:
        if not self._model.can_find:
            raise JobError("not_supported", "this model cannot find similar objects")
        features, region = self._open(request)
        masks = self._model.find(
            features,
            [_relative_box(region, b) for b in request["boxes"]],
            [_relative_box(region, b) for b in request["exclude"]],
            request.get("text"),
            request["threshold"],
        )
        objects = [_object(mask, region) for mask in masks]
        return {"objects": [o for o in objects if o is not None]}


def _free_memory() -> None:
    gc.collect()
    torch = sys.modules.get("torch")
    if torch is not None and torch.cuda.is_available():
        torch.cuda.empty_cache()


def _region(asked: Sequence[float] | None, size: tuple[int, int]) -> Region:
    """看哪一块：[左, 上, 宽, 高] 取整，裁到图里；没给就是整张图。"""
    width, height = size
    if asked is None:
        return 0, 0, width, height
    x, y, w, h = asked
    left, top = min(max(round(x), 0), width - 1), min(max(round(y), 0), height - 1)
    right, bottom = min(round(x + w), width), min(round(y + h), height)
    return left, top, max(right, left + 1), max(bottom, top + 1)


def _relative(region: Region, x: float, y: float) -> tuple[float, float]:
    left, top, right, bottom = region
    return (x - left) / (right - left), (y - top) / (bottom - top)


def _relative_box(region: Region, box: Sequence[float]) -> tuple[float, float, float, float]:
    """[左, 上, 宽, 高] 变成相对的左、上、右、下，超出这一块的裁掉。"""
    x, y, w, h = box
    corners = (*_relative(region, x, y), *_relative(region, x + w, y + h))
    x0, y0, x1, y1 = (min(max(v, 0.0), 1.0) for v in corners)
    return x0, y0, x1, y1


def _object(mask: Any, region: Region) -> dict[str, Any] | None:
    """掩膜变成一个目标，写法见 docs/api/service-api.md 3.23；是空的返回 None。"""
    left, top, right, bottom = region
    columns, rows = mask.grid
    cell = ((right - left) / columns, (bottom - top) / rows)
    outlines = polygons(mask.cells, (left, top), cell)
    if not outlines:
        return None
    xs = [x for outline in outlines for x in outline[::2]]
    ys = [y for outline in outlines for y in outline[1::2]]
    box = [min(xs), min(ys), round(max(xs) - min(xs), 2), round(max(ys) - min(ys), 2)]
    return {"box": box, "polygons": outlines, "score": round(mask.score, 4)}


def serve(annotator: Annotator, requests: queue.Queue[bytes], channel: Channel) -> None:
    while True:
        request = json.loads(requests.get())
        try:
            reply = {"result": annotator.handle(request)}
        except Exception as exc:
            traceback.print_exc()
            reply = {"error": describe_error(exc)}
        channel.send({"type": "reply", "id": request["id"], **reply})


def _receive(fd: int, requests: queue.Queue[bytes]) -> None:
    """收请求。直接读文件描述符，原因见 worker.py。"""
    pending = b""
    while True:
        try:
            chunk = os.read(fd, 65536)
        except OSError:
            chunk = b""
        if not chunk:
            os._exit(EXIT_ORPHANED)
        *lines, pending = (pending + chunk).split(b"\n")
        for line in lines:
            requests.put(line)


def read_job(path: Path) -> dict[str, Any]:
    job = json.loads(path.read_text(encoding="utf-8"))
    if job.get("format") != FORMAT or job.get("version") != VERSION:
        raise JobError(
            "environment_broken",
            f"expected a job file of {FORMAT} version {VERSION}, "
            f"got {job.get('format')!r} version {job.get('version')!r}",
        )
    return job


def main(argv: Sequence[str] | None = None) -> int:
    arguments = sys.argv[1:] if argv is None else argv
    if len(arguments) != 1:
        print("usage: python -m oi_tools.annotator <job file>", file=sys.stderr)
        return 2
    stdin, stdout = take_stdio()
    channel = Channel(lambda data: write_all(stdout, data))
    requests: queue.Queue[bytes] = queue.Queue()
    threading.Thread(target=_receive, args=(stdin, requests), daemon=True).start()
    try:
        job = read_job(Path(arguments[0]))
        from oi_tools.sam_models import load_model

        model = load_model(job["model"], Path(job["weights"]), job["device"])
    except Exception as exc:
        traceback.print_exc()
        channel.send({"type": "error", **describe_error(exc)})
        return EXIT_FAILED
    channel.send({"type": "ready", "device": model.device, "can_find": model.can_find})
    serve(Annotator(model, read_image), requests, channel)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
