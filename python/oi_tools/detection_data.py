# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""读检测、分割的标注（COCO JSON 或 YOLO txt），检查后划分训练集和验证集。

只用标准库。坐标一律换算成占图宽、图高的比例（0~1），所以读标注时不用打开图片。
"""
from __future__ import annotations

import json
import math
import os
import random
from collections import Counter
from collections.abc import Callable, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, NoReturn

IMAGE_EXTENSIONS: frozenset[str] = frozenset({".png", ".jpg", ".jpeg", ".bmp", ".pgm", ".ppm"})

# 数据集目录里自动找的 COCO 标注文件：Roboflow、常见手工命名、Label Studio、CVAT。
COCO_CANDIDATES: tuple[str, ...] = (
    "_annotations.coco.json",
    "annotations.json",
    "result.json",
    "annotations/instances_default.json",
)
# COCO 的 file_name 相对哪个目录：各标注软件的习惯不同，依次试。
_COCO_IMAGE_DIRS: tuple[str, ...] = ("", "images", "images/default")

# 框超出图边不到这个比例的当成标注时手抖，裁到图内；超出更多说明标注和图片对不上。
_EDGE_TOLERANCE = 0.02

Polygon = tuple[tuple[float, float], ...]


class LabelError(ValueError):
    """标注哪里不对。

    code 是给界面用的代码（docs/api/service-api.md 3.20）；file 是出问题的文件或图片，line 是行号，
    说不出时为 None。
    """

    def __init__(
        self, code: str, message: str, file: Path | str | None = None, line: int | None = None
    ) -> None:
        super().__init__(message)
        self.code, self.file, self.line = code, file, line


def _raise(error: LabelError) -> NoReturn:
    raise error


# 读标注时遇到一处不对就调用它。默认直接报错；检查数据集时换成记下来，跳过这一处接着读。
OnError = Callable[[LabelError], None]


@dataclass(frozen=True)
class LabeledObject:
    """一个目标：类别下标、框（左、上、右、下，0~1）和可选的多边形（0~1）。"""

    class_index: int
    box: tuple[float, float, float, float]
    polygons: tuple[Polygon, ...] = ()


@dataclass(frozen=True)
class LabeledImage:
    """一张图和它的目标；没有目标的是良品图。declared_size 是标注文件里写的宽、高。"""

    path: Path
    objects: tuple[LabeledObject, ...]
    declared_size: tuple[int, int] | None = None


@dataclass
class DetectionDataset:
    classes: list[str]
    images: list[LabeledImage]
    notes: list[str] = field(default_factory=list)  # 要告诉用户的事，例如跳过了几张没标的图

    def class_counts(self) -> list[int]:
        """每个类别有多少个目标，顺序同 classes。"""
        counts = Counter(obj.class_index for image in self.images for obj in image.objects)
        return [counts[i] for i in range(len(self.classes))]


def _clean_box(
    left: float, top: float, right: float, bottom: float, where: str
) -> tuple[float, float, float, float]:
    """检查比例坐标的框，略微超出图边的裁到图内。"""
    if not all(math.isfinite(v) for v in (left, top, right, bottom)):
        raise LabelError("bad_box", f"{where}: box coordinates must be finite numbers")
    if right <= left or bottom <= top:
        raise LabelError("bad_box", f"{where}: box width and height must be positive")
    if min(left, top) < -_EDGE_TOLERANCE or max(right, bottom) > 1.0 + _EDGE_TOLERANCE:
        raise LabelError(
            "box_outside_image",
            f"{where}: box lies outside the image "
            f"(relative corners {left:.3f}, {top:.3f}, {right:.3f}, {bottom:.3f})",
        )
    box = (max(left, 0.0), max(top, 0.0), min(right, 1.0), min(bottom, 1.0))
    if box[2] <= box[0] or box[3] <= box[1]:
        raise LabelError("box_outside_image", f"{where}: box lies outside the image")
    return box


def _clean_classes(names: Sequence[Any], file: Path) -> list[str]:
    where = file.name
    classes: list[str] = []
    for index, name in enumerate(names):
        if not isinstance(name, str) or not name.strip():
            raise LabelError("bad_class", f"{where}: class {index} has an empty name", file)
        classes.append(name.strip())
    duplicates = sorted(name for name, count in Counter(classes).items() if count > 1)
    if duplicates:
        raise LabelError(
            "bad_class", f"{where}: duplicate class name(s): {', '.join(duplicates)}", file
        )
    if not classes:
        raise LabelError("bad_class", f"{where}: no classes defined", file)
    return classes


def _coco_polygons(
    segmentation: Any, width: float, height: float, where: str
) -> tuple[Polygon, ...]:
    """把 COCO 的多边形 [[x1, y1, x2, y2, ...], ...] 换算成比例坐标；没有或是 RLE 掩膜时返回空。"""
    if not segmentation or isinstance(segmentation, dict):
        return ()
    polygons: list[Polygon] = []
    for flat in segmentation:
        if not isinstance(flat, list) or len(flat) < 6 or len(flat) % 2 != 0:
            raise LabelError(
                "bad_box", f"{where}: a polygon needs at least 3 points given as x, y pairs"
            )
        values = [float(v) for v in flat]
        if not all(math.isfinite(v) for v in values):
            raise LabelError("bad_box", f"{where}: polygon coordinates must be finite numbers")
        polygons.append(
            tuple(
                (min(max(x / width, 0.0), 1.0), min(max(y / height, 0.0), 1.0))
                for x, y in zip(values[::2], values[1::2], strict=True)
            )
        )
    return tuple(polygons)


def _find_coco_image(file_name: str, root: Path) -> Path | None:
    """在 root 里找标注写的图。写的是绝对路径、指到外面的，只按文件名找，不用外面的图。"""
    relative = Path(os.path.normpath(file_name.replace("\\", "/")))
    inside = relative.anchor == "" and relative.parts[:1] != ("..",)
    for folder in _COCO_IMAGE_DIRS:
        for candidate in (relative, Path(relative.name)) if inside else (Path(relative.name),):
            path = root / folder / candidate
            if path.is_file():
                return path
    return None


def _coco_annotation(
    ann: dict[str, Any], path: Path, size: tuple[int, int], where: str
) -> tuple[tuple[float, float, float, float], tuple[Polygon, ...]]:
    """一条 COCO 标注的框和多边形；没有写框时用多边形的外接框。"""
    width, height = size
    try:
        polygons = _coco_polygons(ann.get("segmentation"), width, height, where)
        bbox = ann.get("bbox")
        if bbox:
            if not isinstance(bbox, list) or len(bbox) != 4:
                raise LabelError("bad_box", f"{where}: bbox must be [x, y, width, height]")
            x, y, w, h = (float(v) for v in bbox)
            corners = (x / width, y / height, (x + w) / width, (y + h) / height)
        elif polygons:
            xs = [x for polygon in polygons for x, _ in polygon]
            ys = [y for polygon in polygons for _, y in polygon]
            corners = (min(xs), min(ys), max(xs), max(ys))
        else:
            raise LabelError("bad_box", f"{where}: neither bbox nor polygon is given")
        return _clean_box(*corners, where), polygons
    except LabelError as exc:
        exc.file = path
        raise
    except (TypeError, ValueError):
        raise LabelError("bad_box", f"{where}: coordinates must be numbers", path) from None


def load_coco(
    json_path: Path, image_root: Path | None = None, on_error: OnError = _raise
) -> DetectionDataset:
    """读 COCO JSON。图片在 image_root（默认是 JSON 所在目录）或它的 images/ 下找。"""
    where = json_path.name

    def bad_file(message: str, line: int | None = None) -> LabelError:
        return LabelError("bad_label_file", f"{where}: {message}", json_path, line)

    try:
        data = json.loads(json_path.read_text(encoding="utf-8-sig"))
    except json.JSONDecodeError as exc:
        raise bad_file(f"not valid JSON ({exc.msg})", exc.lineno) from None
    except (UnicodeDecodeError, RecursionError):
        raise bad_file("not a UTF-8 JSON file") from None
    if not isinstance(data, dict) or not isinstance(data.get("images"), list):
        raise bad_file("not a COCO annotation file (no 'images' list)")
    annotations, all_categories = data.get("annotations") or [], data.get("categories") or []
    lists = {"images": data["images"], "annotations": annotations, "categories": all_categories}
    for name, rows in lists.items():
        if not isinstance(rows, list) or not all(isinstance(row, dict) for row in rows):
            raise bad_file(f"'{name}' must be a list of objects")
    used_ids = {ann.get("category_id") for ann in annotations}
    parents = {cat.get("supercategory") for cat in all_categories}
    # Roboflow 导出时会多一个没有标注的“父类别”，它不是真正的类别。
    categories = [
        cat
        for cat in all_categories
        if cat.get("id") in used_ids or cat.get("name") not in parents
    ]
    classes = _clean_classes([cat.get("name") for cat in categories], json_path)
    class_of_id = {cat.get("id"): index for index, cat in enumerate(categories)}

    root = image_root if image_root is not None else json_path.parent
    sizes: dict[Any, tuple[int, int]] = {}
    paths: dict[Any, Path] = {}
    used: set[Path] = set()
    skipped: set[Any] = set()  # 已经说过不对的图，它的标注不用再说一遍
    for entry in data["images"]:
        image_id, name = entry.get("id"), entry.get("file_name")
        width, height = entry.get("width"), entry.get("height")
        try:
            if image_id in paths:
                raise bad_file(f"duplicate image id {image_id!r}")
            if not isinstance(name, str) or not name:
                raise bad_file(f"image {image_id!r} has no file_name")
            if not isinstance(width, int) or not isinstance(height, int) or min(width, height) <= 0:
                raise bad_file(f"image {name!r} needs a positive integer width and height")
            path = _find_coco_image(name, root)
            if path is None:
                raise LabelError(
                    "missing_image",
                    f"{where}: image file not found: {name} (under {root})",
                    name,
                )
            if path in used:
                raise bad_file(
                    f"two entries are for the same image {path.relative_to(root).as_posix()}"
                )
            used.add(path)
        except LabelError as exc:
            on_error(exc)
            skipped.add(image_id)
            continue
        paths[image_id], sizes[image_id] = path, (width, height)

    objects: dict[Any, list[LabeledObject]] = {image_id: [] for image_id in paths}
    crowds = rle_masks = 0
    for ann in annotations:
        ann_where = f"{where}: annotation {ann.get('id')!r}"
        image_id, category_id = ann.get("image_id"), ann.get("category_id")
        if image_id in skipped:
            continue
        try:
            if image_id not in paths:
                raise bad_file(f"annotation {ann.get('id')!r}: unknown image_id {image_id!r}")
            if category_id not in class_of_id:
                raise LabelError(
                    "bad_class", f"{ann_where}: unknown category_id {category_id!r}", json_path
                )
            if ann.get("iscrowd"):
                crowds += 1
                continue
            rle_masks += isinstance(ann.get("segmentation"), dict)
            path = paths[image_id]
            box, polygons = _coco_annotation(
                ann, path, sizes[image_id], f"{ann_where} on {path.name}"
            )
        except LabelError as exc:
            on_error(exc)
            continue
        objects[image_id].append(LabeledObject(class_of_id[category_id], box, polygons))

    dataset = DetectionDataset(
        classes,
        [LabeledImage(paths[i], tuple(objects[i]), sizes[i]) for i in paths],
    )
    if crowds:
        dataset.notes.append(f"skipped {crowds} crowd annotation(s) (iscrowd=1)")
    if rle_masks:
        dataset.notes.append(
            f"ignored {rle_masks} RLE mask(s); segmentation training needs polygons"
        )
    return dataset


def _read_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8-sig")
    except UnicodeDecodeError:
        raise LabelError("bad_label_file", f"{path.name}: not a UTF-8 text file", path) from None


def _parse_yolo_file(
    label_path: Path, num_classes: int, on_error: OnError
) -> tuple[LabeledObject, ...]:
    objects: list[LabeledObject] = []
    try:
        text = _read_text(label_path)
    except LabelError as exc:
        on_error(exc)
        return ()
    for number, line in enumerate(text.splitlines(), start=1):
        if not line.strip():
            continue
        try:
            objects.append(_parse_yolo_line(line, num_classes, f"{label_path.name}:{number}"))
        except LabelError as exc:
            exc.file, exc.line = label_path, number
            on_error(exc)
    return tuple(objects)


def _parse_yolo_line(line: str, num_classes: int, where: str) -> LabeledObject:
    parts = line.split()
    if len(parts) != 5:
        raise LabelError(
            "bad_label_file",
            f"{where}: expected 'class x_center y_center width height', got {len(parts)} values",
        )
    try:
        class_index = int(parts[0])
        cx, cy, w, h = (float(v) for v in parts[1:])
    except ValueError:
        raise LabelError("bad_label_file", f"{where}: not a number: {line.strip()!r}") from None
    if not 0 <= class_index < num_classes:
        raise LabelError(
            "bad_class",
            f"{where}: class {class_index} is not in classes.txt (0 to {num_classes - 1})",
        )
    return LabeledObject(
        class_index, _clean_box(cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2, where)
    )


def load_yolo(data_dir: Path, on_error: OnError = _raise) -> DetectionDataset:
    """读 YOLO txt：images/ 加 labels/，或者图片和 .txt 放在同一个目录（LabelImg）。

    .txt 为空的是良品图；没有 .txt 的当成还没标，跳过，不能当良品去训练。
    """
    has_split_dirs = (data_dir / "images").is_dir() and (data_dir / "labels").is_dir()
    image_dir = data_dir / "images" if has_split_dirs else data_dir
    label_dir = data_dir / "labels" if has_split_dirs else data_dir
    class_files = [p for p in (data_dir / "classes.txt", label_dir / "classes.txt") if p.is_file()]
    if not class_files:
        raise LabelError("no_labels", f"no COCO JSON and no classes.txt found in {data_dir}")
    names = _read_text(class_files[0]).splitlines()
    classes = _clean_classes([name for name in names if name.strip()], class_files[0])

    images: list[LabeledImage] = []
    unlabeled = 0
    for path in sorted(p for p in image_dir.iterdir() if p.suffix.lower() in IMAGE_EXTENSIONS):
        label_path = label_dir / f"{path.stem}.txt"
        if not label_path.is_file():
            unlabeled += 1
            continue
        images.append(LabeledImage(path, _parse_yolo_file(label_path, len(classes), on_error)))
    dataset = DetectionDataset(classes, images)
    if unlabeled:
        dataset.notes.append(
            f"skipped {unlabeled} image(s) without a .txt label file "
            "(for an image without objects, add an empty .txt)"
        )
    return dataset


def load_dataset(data_dir: Path, on_error: OnError = _raise) -> DetectionDataset:
    """自动识别标注格式并读入：先找 COCO JSON，再按 YOLO txt 读。

    标注有不对的地方时交给 on_error；读不下去的（找不到标注、整个文件坏了）总是抛 LabelError。
    """
    if not data_dir.is_dir():
        raise FileNotFoundError(f"dataset directory not found: {data_dir}")
    found = [data_dir / name for name in COCO_CANDIDATES if (data_dir / name).is_file()]
    if len(found) > 1:
        raise LabelError(
            "bad_label_file",
            f"more than one COCO annotation file in {data_dir}: "
            + ", ".join(str(p.relative_to(data_dir)) for p in found),
            found[1],
        )
    if found:
        dataset = load_coco(found[0], data_dir, on_error)
    else:
        dataset = load_yolo(data_dir, on_error)
    if not any(image.objects for image in dataset.images):
        raise LabelError("no_objects", f"no labeled objects found in {data_dir}")
    return dataset


def drop_unused_classes(dataset: DetectionDataset) -> DetectionDataset:
    """去掉一个目标都没有的类别（LabelImg 自带的 classes.txt 里有十几个用不到的），顺序不变。"""
    counts = dataset.class_counts()
    kept = [i for i, count in enumerate(counts) if count > 0]
    if len(kept) == len(counts):
        return dataset
    dropped = [dataset.classes[i] for i, count in enumerate(counts) if count == 0]
    new_index = {old: new for new, old in enumerate(kept)}
    images = [
        LabeledImage(
            image.path,
            tuple(
                LabeledObject(new_index[obj.class_index], obj.box, obj.polygons)
                for obj in image.objects
            ),
            image.declared_size,
        )
        for image in dataset.images
    ]
    note = f"dropped {len(dropped)} class(es) without any object: {', '.join(dropped)}"
    return DetectionDataset([dataset.classes[i] for i in kept], images, [*dataset.notes, note])


def align_classes(dataset: DetectionDataset, classes: Sequence[str]) -> DetectionDataset:
    """把单独给的验证集的类别下标按名字换成训练集的；有训练集里没有的类别时报错。"""
    used = {dataset.classes[obj.class_index] for image in dataset.images for obj in image.objects}
    unknown = sorted(used - set(classes))
    if unknown:
        raise ValueError(f"validation classes missing from the training set: {', '.join(unknown)}")
    index_of = {name: index for index, name in enumerate(classes)}
    images = [
        LabeledImage(
            image.path,
            tuple(
                LabeledObject(index_of[dataset.classes[obj.class_index]], obj.box, obj.polygons)
                for obj in image.objects
            ),
            image.declared_size,
        )
        for image in dataset.images
    ]
    return DetectionDataset(list(classes), images, list(dataset.notes))


def split_images(
    dataset: DetectionDataset, val_ratio: float, seed: int
) -> tuple[list[LabeledImage], list[LabeledImage]]:
    """按种子固定的随机划分，返回 (训练集, 验证集)，保证每个类别在两边都有。

    从图最少的类别开始分；良品图单独按同样的比例分，验证集里要有良品图才看得出误报。
    """
    if not 0.0 < val_ratio < 1.0:
        raise ValueError(f"val_ratio must be in (0, 1), got {val_ratio!r}")
    images = sorted(dataset.images, key=lambda image: str(image.path))
    random.Random(seed).shuffle(images)
    images_of_class: list[list[int]] = [[] for _ in dataset.classes]
    for number, image in enumerate(images):
        for class_index in {obj.class_index for obj in image.objects}:
            images_of_class[class_index].append(number)

    val: set[int] = set()
    for class_index in sorted(range(len(images_of_class)), key=lambda c: len(images_of_class[c])):
        members = images_of_class[class_index]
        if len(members) < 2:
            raise ValueError(
                f"class {dataset.classes[class_index]!r} appears in only {len(members)} image(s); "
                "at least 2 are needed, one for training and one for validation"
            )
        wanted = min(max(1, round(len(members) * val_ratio)), len(members) - 1)
        for number in members:
            if sum(1 for m in members if m in val) >= wanted:
                break
            # 选它不能让别的类别在训练集里一张都不剩。
            if number not in val and all(
                any(m not in val and m != number for m in images_of_class[c])
                for c in {obj.class_index for obj in images[number].objects}
            ):
                val.add(number)
        if not any(m in val for m in members):
            raise ValueError(
                f"cannot split class {dataset.classes[class_index]!r} between training and "
                "validation; add more images or pass a separate validation set"
            )
    good = [number for number, image in enumerate(images) if not image.objects]
    val.update(good[: round(len(good) * val_ratio)])
    train = [image for number, image in enumerate(images) if number not in val]
    return train, [image for number, image in enumerate(images) if number in val]
