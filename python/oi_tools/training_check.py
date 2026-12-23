# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""刚装好的训练环境能不能用：画几张图，用最小的检测模型训练一轮、导出、评估，记下版本和显卡。

结果写进 <out>/check.json。训练走的是和界面上点“开始训练”一样的代码，这一关过了，后面就只剩数据的
问题。
"""
from __future__ import annotations

import argparse
import json
import shutil
import sys
from collections.abc import Sequence
from importlib import metadata
from pathlib import Path
from typing import Any

from oi_tools.detection_data import load_coco
from oi_tools.train_rfdetr import TrainingHooks, split_dataset, train_on, validate_args

IMAGES = 10
SIZE = 384


def draw_dataset(directory: Path) -> Path:
    """灰底上画几个深色方块，返回 COCO 标注文件。"""
    from PIL import Image, ImageDraw

    directory.mkdir(parents=True)
    images, annotations = [], []
    for n in range(1, IMAGES + 1):
        image = Image.new("RGB", (SIZE, SIZE), (150, 150, 150))
        x, y, side = 30 * n % 290, 47 * n % 290, 40 + 4 * n
        ImageDraw.Draw(image).rectangle((x, y, x + side, y + side), fill=(40, 40, 40))
        image.save(directory / f"{n}.png")
        images.append({"id": n, "file_name": f"{n}.png", "width": SIZE, "height": SIZE})
        box = [x, y, side, side]
        annotations.append({"id": n, "image_id": n, "category_id": 1, "bbox": box})
    labels = directory / "annotations.json"
    categories = [{"id": 1, "name": "block"}]
    data = {"images": images, "annotations": annotations, "categories": categories}
    labels.write_text(json.dumps(data), encoding="utf-8")
    return labels


def find_devices() -> tuple[list[dict[str, Any]], str | None]:
    """能用来训练的显卡；没有时说明原因（没装 CUDA 版时没有原因）。"""
    import torch

    if torch.backends.mps.is_available():
        return [{"id": "mps", "name": "Apple GPU", "memory_bytes": None}], None
    if torch.version.cuda is None:
        return [], None
    try:
        gpu = torch.cuda.get_device_properties(0)
        torch.ones(8, device="cuda").sum().item()  # 太旧的显卡查得到，一算就出错
    except (RuntimeError, AssertionError) as exc:
        return [], str(exc)
    return [{"id": "cuda", "name": gpu.name, "memory_bytes": gpu.total_memory}], None


def train_once(out: Path, device: str, weights: Path | None) -> None:
    work = out / "check"
    labels = draw_dataset(work / "images")
    args = argparse.Namespace(
        data=Path("check"),
        variant="nano",
        out=work / "model",
        init="random" if weights is None else "dinov2",
        backbone_weights=weights,
        epochs=1,
        batch_size=2,
        lr=1e-4,
        no_flip=False,
        val_ratio=0.2,
        seed=0,
        workers=2,  # 和真的训练一样另起读图的进程，Windows 上最容易在这里出错
        device=device,
        name="check",
        license_expr="Apache-2.0",
        source="",
    )
    validate_args(args)
    args.out.mkdir()
    data = load_coco(labels, labels.parent)
    split = split_dataset(data, None, args.val_ratio, args.seed, need_polygons=False)
    train_on(split, args, TrainingHooks())
    shutil.rmtree(work)


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="检查刚装好的训练环境")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--device", choices=("cpu", "cuda"), required=True)
    parser.add_argument("--weights", type=Path)
    args = parser.parse_args(argv)

    import anomalib  # noqa: F401  缺陷检测训练用的，只看装没装好

    devices, gpu_error = find_devices()
    if args.device == "cuda" and not devices:
        print(f"the GPU cannot be used: {gpu_error}", file=sys.stderr)
    train_once(args.out, devices[0]["id"] if devices else "cpu", args.weights)
    versions = {name: metadata.version(name) for name in ("torch", "rfdetr", "anomalib")}
    report = {
        "versions": {"python": sys.version.split()[0], **versions},
        "devices": devices,
        "gpu_error": gpu_error,
    }
    (args.out / "check.json").write_text(json.dumps(report), encoding="utf-8")
    return 0
