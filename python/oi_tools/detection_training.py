# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""目标检测和分割训练共用的数据划分、增强配置、进度回调、ONNX 评估与报告生成。

rfdetr、transformers、torch、numpy、onnxruntime 等均在函数内部按需导入，未安装时仍可导入本模块。
"""
from __future__ import annotations

import argparse
import math
import os
from collections.abc import Sequence
from pathlib import Path
from typing import Any, NamedTuple

from oi_tools import detection_metrics as metrics
from oi_tools.anomaly_common import load_and_preprocess_image
from oi_tools.detection_data import (
    DetectionDataset,
    LabeledImage,
    align_classes,
    drop_unused_classes,
    load_dataset,
    split_images,
)
from oi_tools.model_meta import ModelMeta

OUTPUT_FILES: tuple[str, ...] = ("model.onnx", "model.json", "train_report.json", "checkpoint.pth")
WORK_DIR_NAME = "training"  # 训练中的文件；成功后删掉，失败时留着，里面有已经训练出的检查点


def augmentation(flip: bool) -> dict[str, dict[str, Any]]:
    """训练增强（Albumentations 的名字和参数）；分左右的零件不能左右翻转。"""
    config: dict[str, dict[str, Any]] = {
        "RandomBrightnessContrast": {"brightness_limit": 0.2, "contrast_limit": 0.2, "p": 0.5},
        "GaussianBlur": {"blur_limit": 3, "p": 0.2},
        "GaussNoise": {"std_range": (0.01, 0.05), "p": 0.2},
    }
    return {"HorizontalFlip": {"p": 0.5}, **config} if flip else config


class TrainingHooks:
    """训练时告诉调用者做到哪了、问要不要提前结束。命令行用不着，都是空的。"""

    def stage(self, name: str) -> None:
        """换了一步：prepare、train、export、evaluate。"""

    def training(self, epoch: int, epochs: int, fraction: float) -> None:
        """正在练第几轮（从 1 开始），fraction 是这一轮练了多少（0~1）。每批图调用一次。"""

    def epoch_finished(self, epoch: int, loss: float | None, val_ap50: float | None) -> None:
        """一轮练完，也在验证集上算过了。"""

    def should_stop(self) -> bool:
        """要不要提前结束：马上停下，在验证集上算一次，用目前最好的一轮出模型。"""
        return False


class DataSplit(NamedTuple):
    classes: list[str]
    train: list[LabeledImage]
    val: list[LabeledImage]
    notes: list[str]  # 要告诉用户的事
    # 验证图来自界面里的哪个数据集、它的图片放在哪；界面按它从报告打开那张图的标注。
    val_source: tuple[str, Path] | None = None


def validate_common_args(args: argparse.Namespace, builtin_inits: Sequence[str]) -> None:
    """检查与模型无关的训练参数；有问题在读数据、下载权重之前就报出来。"""
    for name in ("epochs", "batch_size"):
        if getattr(args, name) < 1:
            raise ValueError(f"--{name.replace('_', '-')} must be at least 1")
    if not math.isfinite(args.lr) or args.lr <= 0:
        raise ValueError("--lr must be a positive number")
    if not 0.0 < args.val_ratio < 1.0:
        raise ValueError("--val-ratio must be in (0, 1)")
    if args.init in builtin_inits:
        args.license_expr = args.license_expr or "Apache-2.0"
    elif not Path(args.init).is_file():
        raise FileNotFoundError(f"--init checkpoint not found: {args.init}")
    elif not args.license_expr:
        raise ValueError("--license is required when --init is a checkpoint")


def check_output_dir(out_dir: Path) -> None:
    """已有训练结果或上次没做完的训练目录时报错，不覆盖。"""
    if out_dir.exists() and not out_dir.is_dir():
        raise FileExistsError(f"output path exists and is not a directory: {out_dir}")
    for name in (*OUTPUT_FILES, WORK_DIR_NAME):
        if (out_dir / name).exists():
            raise FileExistsError(f"refusing to overwrite existing {out_dir / name}")


def prepare_split(
    data_dir: Path, val_dir: Path | None, val_ratio: float, seed: int, need_polygons: bool
) -> DataSplit:
    """读数据并划分。"""
    val_data = None if val_dir is None else load_dataset(val_dir)
    return split_dataset(load_dataset(data_dir), val_data, val_ratio, seed, need_polygons)


def split_dataset(
    data: DetectionDataset,
    val_data: DetectionDataset | None,
    val_ratio: float,
    seed: int,
    need_polygons: bool,
) -> DataSplit:
    """分成训练集和验证集；有单独的验证集就用它。数据不合用时抛 ValueError。"""
    dataset = drop_unused_classes(data)
    notes = list(dataset.notes)
    if val_data is None:
        train, val = split_images(dataset, val_ratio, seed)
    else:
        separate = align_classes(val_data, dataset.classes)
        train, val = dataset.images, separate.images
        notes += [f"validation set: {note}" for note in separate.notes]
        shared = {i.path.resolve() for i in train} & {i.path.resolve() for i in val}
        if shared:
            raise ValueError(f"{len(shared)} image(s) are in both the training and validation set")
        counts = DetectionDataset(dataset.classes, val).class_counts()
        missing = [n for n, count in zip(dataset.classes, counts, strict=True) if count == 0]
        if missing:
            notes.append(f"validation set has no object of class(es): {', '.join(missing)}")
    if need_polygons:
        for image in (*train, *val):
            if any(not obj.polygons for obj in image.objects):
                raise ValueError(
                    f"segmentation needs a polygon for every object, but {image.path.name} "
                    "has objects with only a box (export COCO JSON with polygons)"
                )
    if not any(not image.objects for image in val):
        notes.append(
            "no images without objects in the validation set; "
            "false alarms on good parts are not measured"
        )
    return DataSplit(dataset.classes, train, val, notes)


def format_dataset(
    classes: Sequence[str], train: Sequence[LabeledImage], val: Sequence[LabeledImage]
) -> str:
    """训练前打印的数据概况。没有目标的图会当成良品训练，把张数列出来，忘了标的图才看得出来。"""
    lines = []
    for title, images in (("training", train), ("validation", val)):
        counts = DetectionDataset(list(classes), list(images)).class_counts()
        objects = ", ".join(f"{n} {count}" for n, count in zip(classes, counts, strict=True))
        empty = sum(1 for image in images if not image.objects)
        lines.append(f"{title}: {len(images)} images ({empty} without objects); {objects}")
    return "\n".join(lines)


def evaluate_onnx(
    model_dir: Path, meta: ModelMeta, images: Sequence[LabeledImage]
) -> list[metrics.ImageMatches]:
    """用导出的 ONNX 模型按 C++ 的预处理和后处理规则跑验证集，和标注配对。"""
    import numpy as np

    os.environ.setdefault("ORT_DISABLE_TELEMETRY", "1")  # 要在导入之前设
    import onnxruntime

    # 传字节而不是路径，Windows 上中文路径才稳妥。
    session = onnxruntime.InferenceSession(
        (model_dir / "model.onnx").read_bytes(), providers=["CPUExecutionProvider"]
    )
    mean = np.asarray(meta.mean, dtype=np.float32).reshape(3, 1, 1)
    std = np.asarray(meta.std, dtype=np.float32).reshape(3, 1, 1)
    results = []
    for image in images:
        pixels = load_and_preprocess_image(image.path, meta.input_width).numpy()
        dets, labels = session.run(["dets", "labels"], {"input": ((pixels - mean) / std)[None]})
        detections = metrics.decode_outputs(
            dets[0].tolist(), labels[0].tolist(), meta.classes, meta.max_detections
        )
        results.append(metrics.match_image(image.objects, detections))
    return results


def build_report(
    classes: Sequence[str],
    val_images: Sequence[LabeledImage],
    matches: Sequence[metrics.ImageMatches],
    source: tuple[str, Path] | None = None,
) -> dict[str, Any]:
    """验证集的结果：建议阈值、各类别的漏检误报、几个阈值下的取舍、有问题的图。

    source 同 DataSplit.val_source，有的话写上数据集的名字和图在里面的路径。
    """
    suggested = metrics.suggest_threshold(matches)
    threshold = 0.5 if suggested is None else suggested
    problems = []
    for image, match in zip(val_images, matches, strict=True):
        missed, false_alarms = match.missed(threshold), match.false_alarms(threshold)
        if missed or false_alarms:
            problems.append(
                {
                    "image": image.path.name,
                    "missed": [classes[c] for c in missed],
                    "false_alarms": [classes[c] for c in false_alarms],
                }
            )
            if source is not None:
                problems[-1]["path"] = image.path.relative_to(source[1]).as_posix()
    return {
        **({} if source is None else {"val_dataset": source[0]}),
        "suggested_threshold": suggested,
        "threshold": threshold,
        "classes": metrics.class_table(matches, classes, threshold),
        "threshold_table": metrics.threshold_table(matches),
        "problem_images": problems,
    }


def format_summary(report: dict[str, Any], out_dir: Path) -> str:
    """训练结束时打印的摘要。"""
    lines = [
        f"trained {report['model']} -> {out_dir} ({report['train_seconds'] / 60:.1f} min)",
        f"validation at threshold {report['threshold']:.2f} ({report['val_images']} images):",
    ]
    for row in report["classes"]:
        ap = "n/a" if row["ap50"] is None else f"{row['ap50']:.3f}"
        lines.append(
            f"  {row['class']}: found {row['found']}/{row['objects']}, "
            f"missed {row['missed']}, false alarms {row['false_alarms']}, AP50 {ap}"
        )
    if report["suggested_threshold"] is None:
        lines.append("no object was found; check the labels or train for more epochs")
    else:
        lines.append(f"suggested score_threshold for the flow: {report['suggested_threshold']:.2f}")
    return "\n".join(lines)
