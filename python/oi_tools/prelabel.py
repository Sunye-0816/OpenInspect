# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""一批图先自动标：每个类别一个英文词，用 SAM 3 在每张图里找，结果由人确认（任务 032）。"""
from __future__ import annotations

import json
import sys
from collections.abc import Callable, Mapping, Sequence
from pathlib import Path
from typing import Any

from oi_tools.annotator import Annotator, Model, read_image

SUGGESTIONS_FILE = "suggestions.json"
_MAX_OBJECTS = 5000  # 一张图最多几个，和服务一样
_SAME = 0.7  # 外框重叠这么多就是同一个东西

Box = Sequence[float]  # 左、上、宽、高


def prelabel(
    model: Model,
    files: Path,
    images: Sequence[str],
    prompts: Sequence[Mapping[str, Any]],
    threshold: float,
    out: Path,
    on_image: Callable[[int, int], None],
    read: Callable[[Path], Any] = read_image,
) -> dict[str, int]:
    """把 images（相对 files 的路径）都标一遍，写到 out 里。返回几张图里找到了东西、一共几个。

    打不开的图跳过，不算找过。
    """
    size = (0, 0)

    def open_image(path: Path) -> Any:
        nonlocal size
        image = read(path)
        size = image.size
        return image

    annotator = Annotator(model, open_image)
    done: list[dict[str, Any]] = []
    for i, name in enumerate(images):
        try:
            objects = _find_all(annotator, files / name, prompts, threshold)
        except Exception as exc:
            if getattr(exc, "reason", None) != "bad_image":
                raise
            print(f"skipped {name}: {exc}", file=sys.stderr)
        else:
            width, height = size
            done.append({"path": name, "width": width, "height": height, "objects": objects})
            print(f"{name}: {len(objects)}", file=sys.stderr)
        on_image(i + 1, len(images))
    text = json.dumps({"images": done}, ensure_ascii=False)
    (out / SUGGESTIONS_FILE).write_text(text, encoding="utf-8")
    counts = [len(image["objects"]) for image in done]
    return {"images": sum(1 for n in counts if n > 0), "objects": sum(counts)}


def _find_all(
    annotator: Annotator, image: Path, prompts: Sequence[Mapping[str, Any]], threshold: float
) -> list[dict[str, Any]]:
    found: list[dict[str, Any]] = []
    for prompt in prompts:
        request = {
            "method": "find",
            "image": str(image),
            "boxes": [],
            "exclude": [],
            "text": prompt["text"],
            "threshold": threshold,
        }
        for item in annotator.handle(request)["objects"]:
            found.append({"class_id": prompt["class_id"], **item})
    # 两个类别的词可能找到同一个东西，留更像的那个。
    kept: list[dict[str, Any]] = []
    for item in sorted(found, key=lambda o: -o["score"]):
        if all(_overlap(item["box"], other["box"]) <= _SAME for other in kept):
            kept.append(item)
    return kept[:_MAX_OBJECTS]


def _overlap(a: Box, b: Box) -> float:
    """两个外框重叠的部分占合起来的多少。"""
    width = min(a[0] + a[2], b[0] + b[2]) - max(a[0], b[0])
    height = min(a[1] + a[3], b[1] + b[3]) - max(a[1], b[1])
    if width <= 0 or height <= 0:
        return 0.0
    both = width * height
    return both / (a[2] * a[3] + b[2] * b[3] - both)
