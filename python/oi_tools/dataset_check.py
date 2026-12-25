# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""训练前检查数据集：标注对不对、每张图打不打得开、图够不够，一次把问题都找出来。

返回的内容同 docs/api/service-api.md 3.20 的数据集对象。读标注用的代码和训练时一样。
"""
from __future__ import annotations

import json
import os
from collections.abc import Callable, Iterator
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Any

from oi_tools.anomaly_common import MIN_GOOD_IMAGES
from oi_tools.detection_data import (
    IMAGE_EXTENSIONS,
    DetectionDataset,
    LabeledImage,
    LabelError,
    drop_unused_classes,
    load_dataset,
    split_images,
)
from oi_tools.train_rfdetr import coco_dict

MAX_PROBLEMS = 100  # 界面最多列这么多条，总数另外给
COCO_FILE = "annotations.json"  # 检查通过后存成的统一格式，file_name 相对数据集的 files/

_EXIF_ORIENTATION = 0x0112

# 看完了几张、一共几张。
OnImage = Callable[[int, int], None]


class _Problems:
    """收集问题；文件名写成相对数据集目录的，用 / 分隔。"""

    def __init__(self, root: Path) -> None:
        self._root = root
        self.count = 0
        self.first: list[dict[str, Any]] = []

    def __call__(self, error: LabelError) -> None:
        self.count += 1
        if len(self.first) < MAX_PROBLEMS:
            file = error.file
            if isinstance(file, Path):
                file = file.relative_to(self._root).as_posix()
            self.first.append(
                {"code": error.code, "file": file, "line": error.line, "message": str(error)}
            )


def read_image_size(path: Path) -> tuple[int, int]:
    """把图整个解码一遍，返回按 EXIF 方向转正后的宽、高。打不开、只有半张时抛 LabelError。"""
    from PIL import Image

    try:
        with Image.open(path) as image:
            orientation = image.getexif().get(_EXIF_ORIENTATION, 1)
            image.load()  # 只读文件头看不出图坏在后半截
            width, height = image.size
    except Exception as exc:  # 坏图什么异常都可能有
        raise LabelError("bad_image", f"{path.name}: cannot read the image ({exc})", path) from exc
    return (height, width) if orientation in (5, 6, 7, 8) else (width, height)


def _read_sizes(
    paths: list[Path], problems: _Problems, on_image: OnImage
) -> Iterator[tuple[int, int] | None]:
    """依次给出每张图的宽、高，打不开的记下来，给 None。解码不占 GIL，几张一起读。"""

    def read(path: Path) -> tuple[int, int] | LabelError:
        try:
            return read_image_size(path)
        except LabelError as exc:
            return exc

    with ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 1)) as pool:
        for done, result in enumerate(pool.map(read, paths), start=1):
            on_image(done, len(paths))
            if isinstance(result, LabelError):
                problems(result)
                yield None
            else:
                yield result


def image_files(folder: Path) -> list[Path]:
    if not folder.is_dir():
        return []
    return sorted(p for p in folder.rglob("*") if p.suffix.lower() in IMAGE_EXTENSIONS)


def _check_images(
    dataset: DetectionDataset, problems: _Problems, on_image: OnImage
) -> list[tuple[int, int]]:
    """每张图都打开看一遍，尺寸要和标注里写的一样。返回每张图的宽、高。"""
    sizes = []
    paths = [image.path for image in dataset.images]
    for image, size in zip(
        dataset.images, _read_sizes(paths, problems, on_image), strict=True
    ):
        declared = image.declared_size
        if size is not None and declared is not None and declared != size:
            problems(
                LabelError(
                    "size_mismatch",
                    f"{image.path.name} is {size[0]}x{size[1]} but its labels were made for "
                    f"{declared[0]}x{declared[1]}",
                    image.path,
                )
            )
        sizes.append(size or declared or (1, 1))
    return sizes


def _check_split(dataset: DetectionDataset, problems: _Problems) -> None:
    images_of_class = _images_of_class(dataset)
    few = [n for n, count in zip(dataset.classes, images_of_class, strict=True) if count < 2]
    for name in few:
        problems(
            LabelError(
                "too_few_images",
                f"class {name!r} appears in only 1 image; at least 2 are needed, one for training "
                "and one for validation",
            )
        )
    if not few:
        try:
            split_images(dataset, val_ratio=0.2, seed=0)
        except ValueError as exc:
            problems(LabelError("too_few_images", str(exc)))


def _images_of_class(dataset: DetectionDataset) -> list[int]:
    """每个类别出现在几张图里。"""
    counts = [0] * len(dataset.classes)
    for image in dataset.images:
        for class_index in {obj.class_index for obj in image.objects}:
            counts[class_index] += 1
    return counts


def _write_coco(
    dataset: DetectionDataset, sizes: list[tuple[int, int]], root: Path, out_dir: Path
) -> None:
    # Windows 不分大小写，标注里的名字可能和文件的不一样；标注页按名字认图，要写成真的文件名。
    on_disk = [path.relative_to(root).as_posix() for path in image_files(root)]
    real_names = {name.casefold(): name for name in on_disk} | {name: name for name in on_disk}

    def file_name(image: LabeledImage) -> str:
        name = image.path.relative_to(root).as_posix()
        return real_names.get(name) or real_names.get(name.casefold(), name)

    entries: list[tuple[str, int, int, LabeledImage]] = [
        (file_name(image), *size, image) for image, size in zip(dataset.images, sizes, strict=True)
    ]
    out_dir.mkdir(parents=True)
    (out_dir / COCO_FILE).write_text(
        json.dumps(coco_dict(dataset.classes, entries), ensure_ascii=False), encoding="utf-8"
    )


def check_labeled(files: Path, coco_dir: Path, on_image: OnImage) -> dict[str, Any]:
    """检查标好的图片；没问题时在 coco_dir 里写一份统一格式的标注。"""
    problems = _Problems(files)
    summary = None
    try:
        dataset = drop_unused_classes(load_dataset(files, problems))
        sizes = _check_images(dataset, problems, on_image)
        if problems.count == 0:
            _check_split(dataset, problems)
        summary = {
            "images": len(dataset.images),
            "good_images": sum(1 for image in dataset.images if not image.objects),
            "skipped_images": len(set(image_files(files)) - {i.path for i in dataset.images}),
            "has_polygons": all(obj.polygons for i in dataset.images for obj in i.objects),
            "classes": [
                {"name": name, "objects": objects, "images": images}
                for name, objects, images in zip(
                    dataset.classes,
                    dataset.class_counts(),
                    _images_of_class(dataset),
                    strict=True,
                )
            ],
        }
        if problems.count == 0:
            _write_coco(dataset, sizes, files, coco_dir)
    except LabelError as exc:
        # 有的标注读不出来，剩下的一个目标都没有：前面已经说过哪里不对了。
        if exc.code != "no_objects" or problems.count == 0:
            problems(exc)
    return _result(summary, problems)


def check_good_defect(files: Path, on_image: OnImage) -> dict[str, Any]:
    """检查缺陷检测用的良品图（good/）和可选的缺陷图（defect/）。"""
    problems = _Problems(files)
    good, defect = image_files(files / "good"), image_files(files / "defect")
    for _ in _read_sizes(good + defect, problems, on_image):
        pass
    if len(good) < MIN_GOOD_IMAGES:
        problems(
            LabelError(
                "too_few_images",
                f"only {len(good)} good image(s), at least {MIN_GOOD_IMAGES} are needed",
            )
        )
    summary = {
        "images": len(good) + len(defect),
        "good_images": len(good),
        "defect_images": len(defect),
    }
    return _result(summary, problems)


def _result(summary: dict[str, Any] | None, problems: _Problems) -> dict[str, Any]:
    return {
        "ok": problems.count == 0,
        "summary": summary,
        "problem_count": problems.count,
        "problems": problems.first,
    }
