# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""用自己标好的图片训练 RF-DETR 检测或分割模型，导出后在验证集上算漏检和误报。

标注格式见 oi_tools.detection_data，初始权重见 oi_tools.rfdetr_init。rfdetr、torch、onnxruntime、
cv2、PIL 都在函数内部按需导入，未安装时仍可导入本模块并运行单元测试。
"""
from __future__ import annotations

import argparse
import contextlib
import functools
import json
import math
import os
import shutil
import sys
import time
from collections.abc import Iterator, Sequence
from dataclasses import dataclass
from importlib import metadata as importlib_metadata
from pathlib import Path
from typing import Any, NamedTuple

from oi_tools import detection_metrics as metrics
from oi_tools.detection_data import (
    DetectionDataset,
    LabeledImage,
    align_classes,
    drop_unused_classes,
    load_dataset,
    split_images,
)
from oi_tools.export_rfdetr import (
    _configure_console_streams,
    _safe_print,
    check_checkpoint_size,
    export_rfdetr,
    task_for_variant,
    validate_variant,
)
from oi_tools.model_meta import ModelMeta
from oi_tools.rfdetr_init import (
    DINOV2_REPO,
    fetch_backbone,
    official_weight_md5,
    reject_official_weights,
    write_dinov2_checkpoint,
)
from oi_tools.train_dinomaly import DEVICES, _resolve_device, load_and_preprocess_image

OUTPUT_FILES: tuple[str, ...] = ("model.onnx", "model.json", "train_report.json", "checkpoint.pth")
WORK_DIR_NAME = "training"  # 训练中的文件；成功后删掉，失败时留着，里面有已经训练出的检查点

_EXIF_ORIENTATION = 0x0112
# 短边不小于它的 JPEG，rfdetr 训练时会直接解码成一半或更小，等于带了抗锯齿。
_LARGE_JPEG_SIDE = 1200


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


def validate_args(args: argparse.Namespace) -> None:
    """检查参数取值；有问题在读数据、下载权重之前就报出来。"""
    validate_variant(args.variant)
    for name in ("epochs", "batch_size"):
        if getattr(args, name) < 1:
            raise ValueError(f"--{name.replace('_', '-')} must be at least 1")
    if args.workers < 0:
        raise ValueError("--workers must not be negative")
    if not math.isfinite(args.lr) or args.lr <= 0:
        raise ValueError("--lr must be a positive number")
    if not 0.0 < args.val_ratio < 1.0:
        raise ValueError("--val-ratio must be in (0, 1)")
    if args.init in ("dinov2", "random"):
        args.license_expr = args.license_expr or "Apache-2.0"
    elif not Path(args.init).is_file():
        raise FileNotFoundError(f"--init checkpoint not found: {args.init}")
    elif not args.license_expr:
        raise ValueError("--license is required when --init is a checkpoint")
    if args.backbone_weights is not None and args.init != "dinov2":
        raise ValueError("--backbone-weights is only for --init dinov2")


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


def coco_dict(
    classes: Sequence[str], entries: Sequence[tuple[str, int, int, LabeledImage]]
) -> dict[str, Any]:
    """生成 rfdetr 要的 COCO 标注；entries 是（文件名、宽、高、标注），类别 ID 从 0 连续编号。"""
    images, annotations = [], []
    for image_id, (name, width, height, image) in enumerate(entries):
        images.append({"id": image_id, "file_name": name, "width": width, "height": height})
        for obj in image.objects:
            left, top, right, bottom = obj.box
            w, h = (right - left) * width, (bottom - top) * height
            annotations.append(
                {
                    "id": len(annotations) + 1,
                    "image_id": image_id,
                    "category_id": obj.class_index,
                    "bbox": [left * width, top * height, w, h],
                    "area": w * h,
                    "iscrowd": 0,
                    "segmentation": [
                        [v for x, y in polygon for v in (x * width, y * height)]
                        for polygon in obj.polygons
                    ],
                }
            )
    # supercategory 写 none，rfdetr 才不会把没有上级的类别当成分组去掉。
    categories = [
        {"id": index, "name": name, "supercategory": "none"} for index, name in enumerate(classes)
    ]
    return {"images": images, "annotations": annotations, "categories": categories}


@dataclass(frozen=True)
class _ImageInfo:
    size: tuple[int, int]  # 按 EXIF 方向转正后的宽、高
    rotated: bool
    usable_as_is: bool  # rfdetr 直接读这个文件，得到的像素和 C++ 读图一样


def _inspect_image(path: Path) -> _ImageInfo:
    """只读文件头，不解码。"""
    from PIL import Image

    with Image.open(path) as image:
        orientation = int(image.getexif().get(_EXIF_ORIENTATION, 1))
        width, height = image.size
        large_jpeg = image.format == "JPEG" and min(width, height) >= _LARGE_JPEG_SIDE
        usable = image.mode in ("L", "RGB") and orientation == 1 and not large_jpeg
    size = (height, width) if orientation in (5, 6, 7, 8) else (width, height)
    return _ImageInfo(size, orientation != 1, usable)


def _write_png(path: Path, bgr: Any) -> None:
    import cv2

    ok, encoded = cv2.imencode(".png", bgr)
    if not ok:
        raise RuntimeError(f"failed to encode {path}")
    path.write_bytes(encoded.tobytes())  # cv2.imwrite 在 Windows 上写不了中文路径


def _write_training_image(source: Path, folder: Path, stem: str, usable_as_is: bool) -> str:
    """把训练图放进数据集：能直接用的硬链接或复制，其余按 C++ 读图的规则转成 8 位 PNG。"""
    if usable_as_is:
        name = stem + source.suffix.lower()
        try:
            os.link(source, folder / name)
        except OSError:  # 不在同一个盘，或文件系统不支持硬链接
            shutil.copyfile(source, folder / name)
        return name
    import cv2
    import numpy as np

    data = np.frombuffer(source.read_bytes(), dtype=np.uint8)
    array = cv2.imdecode(data, cv2.IMREAD_ANYDEPTH | cv2.IMREAD_ANYCOLOR)
    if array is None:
        raise ValueError(f"failed to decode image file: {source}")
    if array.dtype == np.uint16:
        array = (array // 257).astype(np.uint8)
    if array.dtype != np.uint8:
        raise ValueError(f"unsupported pixel type {array.dtype} in {source}")
    _write_png(folder / f"{stem}.png", array[:, :, :3] if array.ndim == 3 else array)
    return f"{stem}.png"


def write_split(
    classes: Sequence[str], images: Sequence[LabeledImage], folder: Path, resolution: int | None
) -> None:
    """写出 rfdetr 的一个数据划分。

    resolution 不为空时（验证集）图片先按 C++ 的预处理缩放到 R × R：rfdetr 验证时的缩放带抗锯齿，
    和 C++ 不同；先缩放好就不会再缩放，挑最好的一轮时看到的图和软件里看到的一样。
    """
    folder.mkdir(parents=True)
    entries: list[tuple[str, int, int, LabeledImage]] = []
    for number, image in enumerate(images):
        info = _inspect_image(image.path)
        size = info.size
        if image.declared_size is not None and image.declared_size != size:
            raise ValueError(
                f"{image.path.name} is {size[0]}x{size[1]} but its labels were made for "
                f"{image.declared_size[0]}x{image.declared_size[1]}"
                + (" (the photo has an EXIF rotation)" if info.rotated else "")
            )
        stem = f"{number:06d}"
        if resolution is None:
            name = _write_training_image(image.path, folder, stem, info.usable_as_is)
        else:
            tensor = load_and_preprocess_image(image.path, resolution)
            rgb = (tensor * 255.0).round().byte().permute(1, 2, 0).numpy()
            name, size = f"{stem}.png", (resolution, resolution)
            _write_png(folder / name, rgb[:, :, ::-1])
        entries.append((name, *size, image))
    # 中文写成 \uXXXX：pycocotools 按系统编码读这个文件，中文 Windows 上不是 UTF-8。
    (folder / "_annotations.coco.json").write_text(
        json.dumps(coco_dict(classes, entries)), encoding="ascii"
    )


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


def _initial_checkpoint(args: argparse.Namespace, num_classes: int, work_dir: Path) -> str | None:
    """准备 rfdetr 的 pretrain_weights；随机起步时返回 None。"""
    import rfdetr

    if args.init == "random":
        return None
    if args.init != "dinov2":
        checkpoint = Path(args.init).resolve()
        reject_official_weights(checkpoint, official_weight_md5())
        check_checkpoint_size(checkpoint, args.variant)
        return str(checkpoint)
    path = work_dir / "init.pth"
    model_class = getattr(rfdetr, validate_variant(args.variant)[0])
    write_dinov2_checkpoint(model_class, num_classes, fetch_backbone(args.backbone_weights), path)
    return str(path)


@contextlib.contextmanager
def _report_epochs(hooks: TrainingHooks) -> Iterator[list[int]]:
    """让 rfdetr 训练时调用 hooks；给出的列表里是练完的轮。

    RFDETR.train() 没有进度回调的参数，但它每次都从 rfdetr.training 取 build_trainer，所以换成带着
    我们的 Lightning 回调的那一个。升级 rfdetr 时要重测。
    """
    import rfdetr.training
    from pytorch_lightning import Callback

    finished: list[int] = []

    class Progress(Callback):  # type: ignore[misc]
        def on_train_batch_end(
            self, trainer: Any, pl_module: Any, outputs: Any, batch: Any, batch_idx: int
        ) -> None:
            fraction = (batch_idx + 1) / trainer.num_training_batches
            hooks.training(trainer.current_epoch + 1, trainer.max_epochs, fraction)
            if hooks.should_stop():
                trainer.should_stop = True  # 和 rfdetr 自己的早停一样

        def on_train_epoch_end(self, trainer: Any, pl_module: Any) -> None:
            loss, ap50 = (
                None if value is None else float(value)
                for value in map(trainer.callback_metrics.get, ("train/loss", "val/mAP_50"))
            )
            finished.append(trainer.current_epoch + 1)
            hooks.epoch_finished(finished[-1], loss, ap50)

    original = rfdetr.training.build_trainer
    rfdetr.training.build_trainer = functools.partial(original, extra_callbacks=[Progress()])
    try:
        yield finished
    finally:
        rfdetr.training.build_trainer = original


def _source_text(args: argparse.Namespace, num_images: int) -> str:
    start = {
        "dinov2": f"backbone {DINOV2_REPO} (Apache-2.0)",
        "random": "random initialization",
    }.get(args.init)
    if start is None:
        checkpoint = Path(args.init).resolve()
        start = f"fine-tuned from {checkpoint.parent.name}/{checkpoint.name}"
    parts = [start, f"trained on {args.data.resolve().name} ({num_images} images)"]
    return "; ".join([*parts, args.source.strip()] if args.source.strip() else parts)


def train(args: argparse.Namespace) -> dict[str, Any]:
    """完整流程：检查、准备数据、训练、导出、在验证集上评估、写出结果。返回报告内容。"""
    validate_args(args)
    check_output_dir(args.out)
    split = prepare_split(
        args.data,
        args.val_data,
        args.val_ratio,
        args.seed,
        need_polygons=task_for_variant(args.variant) == "segment",
    )
    return train_on(split, args, TrainingHooks())


def train_on(split: DataSplit, args: argparse.Namespace, hooks: TrainingHooks) -> dict[str, Any]:
    """用分好的数据训练，args.data 只用来起名字；别的同 train()，args 要先过 validate_args。"""
    class_name, resolution = validate_variant(args.variant)
    classes, train_images, val_images, notes, val_source = split
    hooks.stage("prepare")
    _safe_print(format_dataset(classes, train_images, val_images))
    for note in notes:
        _safe_print(f"note: {note}")

    # albumentations 导入时会联网查新版本，并建议换成 AGPL 的 AlbumentationsX。
    os.environ.setdefault("NO_ALBUMENTATIONS_UPDATE", "1")
    import rfdetr

    device = _resolve_device(args.device)
    work_dir = args.out.resolve() / WORK_DIR_NAME
    dataset_dir, fit_dir = work_dir / "dataset", work_dir / "fit"
    work_dir.mkdir(parents=True)
    try:
        initial = _initial_checkpoint(args, len(classes), work_dir)
        write_split(classes, train_images, dataset_dir / "train", None)
        write_split(classes, val_images, dataset_dir / "valid", resolution)
        model = getattr(rfdetr, class_name)(
            pretrain_weights=initial,
            num_classes=len(classes),
            device="cpu",  # 只是占位；训练用 train() 的 device，导出时重新读检查点
        )
    except BaseException:  # 还没开始训练，没有要留的东西
        shutil.rmtree(work_dir, ignore_errors=True)
        raise
    hooks.stage("train")
    start = time.perf_counter()
    with _report_epochs(hooks) as finished_epochs:
        model.train(
            dataset_dir=str(dataset_dir),
            output_dir=str(fit_dir),
            epochs=args.epochs,
            batch_size=min(args.batch_size, len(train_images)),
            lr=args.lr,
            lr_encoder=args.lr * 1.5,  # rfdetr 默认的比例
            lr_scheduler="cosine",
            lr_scheduler_kwargs={"min_factor": 0.05},
            warmup_epochs=1.0,
            checkpoint_interval=args.epochs,  # 每个完整检查点约 480 MB，不逐个留
            # 软件只用一个分辨率、缩放不带抗锯齿。下面三项让训练图也从原图一次缩放到 R × R，方式一样
            # （rfdetr 默认先放大到几个尺寸里最大的再缩小；torchvision 和 kornia 的缩放带抗锯齿）。
            multi_scale=False,
            augmentation_backend="albumentations",
            aug_config=augmentation(not args.no_flip),
            num_workers=args.workers,
            device=device,
            seed=args.seed,
            tensorboard=False,
        )
    seconds = time.perf_counter() - start

    hooks.stage("export")
    # 检查点用复制不用移动：Windows 上还被打开着的文件不能移动，不能为此丢掉训练几个小时的结果。
    checkpoint = work_dir / "checkpoint.pth"
    shutil.copyfile(fit_dir / "checkpoint_best_total.pth", checkpoint)
    export_dir = work_dir / "export"
    meta = export_rfdetr(
        variant=args.variant,
        out_dir=export_dir,
        checkpoint=checkpoint,
        license_expr=args.license_expr,
        name=args.name or f"rf-detr-{args.variant}-{args.data.resolve().name}",
        extra_source=_source_text(args, len(train_images)),
    )
    if [name for name in meta.classes if name] != classes:
        raise RuntimeError(f"exported classes {meta.classes} do not match the dataset {classes}")

    hooks.stage("evaluate")
    report = {
        "model": meta.name,
        "variant": args.variant,
        "init": args.init,
        "versions": {p: importlib_metadata.version(p) for p in ("rfdetr", "torch")},
        "device": device,
        "epochs": args.epochs,
        "finished_epochs": len(finished_epochs),  # 提前结束时比 epochs 少
        "batch_size": args.batch_size,
        "lr": args.lr,
        "seed": args.seed,
        "train_images": len(train_images),
        "val_images": len(val_images),
        "train_seconds": round(seconds, 1),
        "notes": notes,
        **build_report(
            classes, val_images, evaluate_onnx(export_dir, meta, val_images), val_source
        ),
    }
    (export_dir / "train_report.json").write_text(
        json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
    )
    shutil.copyfile(checkpoint, export_dir / "checkpoint.pth")
    for name in OUTPUT_FILES:
        shutil.move(str(export_dir / name), str(args.out / name))
    shutil.rmtree(work_dir, ignore_errors=True)
    return report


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


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="python3 -m oi_tools.train_rfdetr",
        description="用自己标好的图片训练 RF-DETR 检测或分割模型，并导出 model.onnx 和 model.json",
    )
    p.add_argument("--data", required=True, type=Path, help="数据集目录（COCO JSON 或 YOLO txt）")
    p.add_argument("--variant", required=True, help="模型尺寸，如 nano、seg-nano，同 export_rfdetr")
    p.add_argument("--out", required=True, type=Path, help="输出目录（已有结果时报错不覆盖）")
    p.add_argument("--val-data", type=Path, default=None, help="单独的验证集目录（默认自动划分）")
    p.add_argument("--val-ratio", type=float, default=0.2, help="自动划分时验证集的比例")
    p.add_argument(
        "--init", default="dinov2", help="初始权重：dinov2（默认）、random，或自己训练过的检查点"
    )
    p.add_argument(
        "--backbone-weights", type=Path, default=None, help="提前下载好的 dinov2-small 权重文件"
    )
    p.add_argument("--epochs", type=int, default=100, help="训练轮数（默认 100）")
    p.add_argument("--batch-size", type=int, default=8, help="批大小，显存不够时调小（默认 8）")
    p.add_argument("--lr", type=float, default=1e-4, help="检测头的学习率（默认 1e-4）")
    p.add_argument("--no-flip", action="store_true", help="不做左右翻转（零件分左右时用）")
    p.add_argument("--seed", type=int, default=0, help="随机种子（默认 0）")
    p.add_argument("--workers", type=int, default=2, help="读图的进程数（默认 2）")
    p.add_argument("--device", choices=DEVICES, default="auto", help="训练设备（默认自动选）")
    p.add_argument("--name", default=None, help="模型名（默认 rf-detr-<尺寸>-<数据集目录名>）")
    p.add_argument(
        "--license",
        dest="license_expr",
        default=None,
        help="模型的 SPDX 许可证（默认 Apache-2.0；--init 是检查点时必填）",
    )
    p.add_argument("--source", default="", help="附加的来源说明，写进 model.json 的 source")
    return p


def main(argv: Sequence[str] | None = None) -> int:
    _configure_console_streams()
    args = build_arg_parser().parse_args(argv)
    try:
        report = train(args)
    except Exception as exc:
        _safe_print(f"error: {exc}", file=sys.stderr)
        if (args.out / WORK_DIR_NAME).is_dir():
            _safe_print(f"training files are kept in {args.out / WORK_DIR_NAME}", file=sys.stderr)
        return 1
    _safe_print(format_summary(report, args.out))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
