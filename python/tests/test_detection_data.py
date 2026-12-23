# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""oi_tools.detection_data 的测试：读 COCO、YOLO 标注，检查和划分（只用标准库）。"""
from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from oi_tools import detection_data as dd


def write_coco(root: Path, name: str = "annotations.json", **overrides: Any) -> Path:
    """写一份两张图、两个类别的 COCO 标注；图片只是空文件，读标注时不会打开。"""
    data: dict[str, Any] = {
        "categories": [{"id": 3, "name": "划痕"}, {"id": 7, "name": "孔"}],
        "images": [
            {"id": 1, "file_name": "件一.png", "width": 200, "height": 100},
            {"id": 2, "file_name": "b.png", "width": 200, "height": 100},
        ],
        "annotations": [
            {"id": 10, "image_id": 1, "category_id": 7, "bbox": [20, 10, 40, 30]},
            {"id": 11, "image_id": 1, "category_id": 3, "bbox": [100, 50, 100, 50]},
        ],
    }
    data.update(overrides)
    path = root / name
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, ensure_ascii=False), encoding="utf-8")
    return path


def touch_images(folder: Path, *names: str) -> None:
    folder.mkdir(parents=True, exist_ok=True)
    for name in names:
        (folder / name).touch()


def write_yolo(root: Path, labels: dict[str, str | None], classes: str = "孔\n划痕\n") -> Path:
    """写 LabelImg 式的目录；值为 None 的图没有 .txt。"""
    root.mkdir(parents=True, exist_ok=True)
    (root / "classes.txt").write_text(classes, encoding="utf-8")
    for name, text in labels.items():
        (root / name).touch()
        if text is not None:
            (root / name).with_suffix(".txt").write_text(text, encoding="utf-8")
    return root


def make_dataset(per_image: list[list[int]], num_classes: int) -> dd.DetectionDataset:
    box = (0.1, 0.1, 0.2, 0.2)
    return dd.DetectionDataset(
        [f"c{i}" for i in range(num_classes)],
        [
            dd.LabeledImage(Path(f"{n:03d}.png"), tuple(dd.LabeledObject(c, box) for c in classes))
            for n, classes in enumerate(per_image)
        ],
    )


@pytest.mark.parametrize(
    ("json_name", "image_folder"),
    [
        ("_annotations.coco.json", ""),
        ("annotations.json", "images"),
        ("result.json", "images"),
        ("annotations/instances_default.json", "images/default"),
    ],
)
def test_load_coco_layouts(tmp_path: Path, json_name: str, image_folder: str) -> None:
    root = tmp_path / "数据集"
    touch_images(root / image_folder, "件一.png", "b.png")
    write_coco(root, json_name)
    ds = dd.load_dataset(root)
    assert ds.classes == ["划痕", "孔"]
    assert [image.path.name for image in ds.images] == ["件一.png", "b.png"]
    first = ds.images[0]
    assert first.declared_size == (200, 100)
    assert first.objects[0].class_index == 1
    assert first.objects[0].box == pytest.approx((0.1, 0.1, 0.3, 0.4))
    assert first.objects[1].box == pytest.approx((0.5, 0.5, 1.0, 1.0))
    assert ds.images[1].objects == ()  # 列出但没有标注的是良品图
    assert ds.class_counts() == [1, 1]


def test_load_coco_windows_path_in_file_name(tmp_path: Path) -> None:
    touch_images(tmp_path / "images", "a.png")
    images = [{"id": 1, "file_name": "images\\a.png", "width": 200, "height": 100}]
    write_coco(tmp_path, images=images)
    assert dd.load_dataset(tmp_path).images[0].path == tmp_path / "images" / "a.png"


def test_load_coco_polygons_and_masks(tmp_path: Path) -> None:
    touch_images(tmp_path, "件一.png", "b.png")
    triangle = [20, 10, 60, 10, 20, 40]
    annotations = [
        {"id": 1, "image_id": 1, "category_id": 7, "segmentation": [triangle]},
        {"id": 2, "image_id": 1, "category_id": 3, "bbox": [1, 1, 5, 5],
         "segmentation": {"counts": "x", "size": [100, 200]}},
        {"id": 3, "image_id": 2, "category_id": 3, "bbox": [1, 1, 5, 5], "iscrowd": 1},
    ]
    write_coco(tmp_path, annotations=annotations)
    ds = dd.load_dataset(tmp_path)
    polygon_only, rle = ds.images[0].objects
    assert polygon_only.box == pytest.approx((0.1, 0.1, 0.3, 0.4))
    assert polygon_only.polygons == (((0.1, 0.1), (0.3, 0.1), (0.1, 0.4)),)
    assert rle.polygons == ()
    assert ds.images[1].objects == ()
    assert len(ds.notes) == 2


def test_load_coco_drops_roboflow_parent_category(tmp_path: Path) -> None:
    touch_images(tmp_path, "件一.png", "b.png")
    categories = [
        {"id": 0, "name": "defects", "supercategory": "none"},
        {"id": 3, "name": "scratch", "supercategory": "defects"},
        {"id": 7, "name": "hole", "supercategory": "defects"},
    ]
    write_coco(tmp_path, categories=categories)
    assert dd.load_dataset(tmp_path).classes == ["scratch", "hole"]


@pytest.mark.parametrize(
    ("annotation", "message"),
    [
        ({"image_id": 9, "category_id": 7, "bbox": [0, 0, 1, 1]}, "unknown image_id"),
        ({"image_id": 1, "category_id": 5, "bbox": [0, 0, 1, 1]}, "unknown category_id"),
        ({"image_id": 1, "category_id": 7}, "neither bbox nor polygon"),
        ({"image_id": 1, "category_id": 7, "bbox": [0, 0, 0, 5]}, "must be positive"),
        ({"image_id": 1, "category_id": 7, "bbox": [0, 0, 1]}, "bbox must be"),
        ({"image_id": 1, "category_id": 7, "bbox": [190, 0, 40, 5]}, "outside the image"),
        ({"image_id": 1, "category_id": 7, "segmentation": [[1, 2, 3, 4]]}, "at least 3 points"),
    ],
)
def test_load_coco_rejects_bad_annotations(
    tmp_path: Path, annotation: dict[str, Any], message: str
) -> None:
    touch_images(tmp_path, "件一.png", "b.png")
    write_coco(tmp_path, annotations=[{"id": 1, **annotation}])
    with pytest.raises(ValueError, match=message):
        dd.load_dataset(tmp_path)


def test_load_coco_reports_missing_image(tmp_path: Path) -> None:
    touch_images(tmp_path, "b.png")
    write_coco(tmp_path)
    with pytest.raises(FileNotFoundError, match="件一.png"):
        dd.load_dataset(tmp_path)


def test_load_dataset_rejects_ambiguous_or_empty(tmp_path: Path) -> None:
    with pytest.raises(FileNotFoundError, match="not found"):
        dd.load_dataset(tmp_path / "没有")
    with pytest.raises(FileNotFoundError, match="classes.txt"):
        dd.load_dataset(tmp_path)
    touch_images(tmp_path, "件一.png", "b.png")
    write_coco(tmp_path)
    write_coco(tmp_path, "result.json")
    with pytest.raises(ValueError, match="more than one"):
        dd.load_dataset(tmp_path)


def test_load_yolo_labelimg_folder(tmp_path: Path) -> None:
    root = write_yolo(
        tmp_path / "零件", {"a.PNG": "1 0.5 0.5 0.2 0.4\n\n", "good.jpg": "", "todo.jpg": None}
    )
    ds = dd.load_dataset(root)
    assert ds.classes == ["孔", "划痕"]
    assert [image.path.name for image in ds.images] == ["a.PNG", "good.jpg"]
    assert ds.images[0].objects[0].box == pytest.approx((0.4, 0.3, 0.6, 0.7))
    assert ds.images[1].objects == ()
    assert "skipped 1 image(s)" in ds.notes[0]


def test_load_yolo_split_folders(tmp_path: Path) -> None:
    touch_images(tmp_path / "images", "a.png")
    write_yolo(tmp_path / "labels", {})
    (tmp_path / "labels" / "a.txt").write_text("0 0.5 0.5 1.02 1.0\n", encoding="utf-8-sig")
    ds = dd.load_dataset(tmp_path)
    assert ds.images[0].path == tmp_path / "images" / "a.png"
    assert ds.images[0].objects[0].box == (0.0, 0.0, 1.0, 1.0)  # 略微超出的裁到图内


@pytest.mark.parametrize(
    ("line", "message"),
    [
        ("2 0.5 0.5 0.1 0.1", "a.txt:1: class 2 is not in classes.txt"),
        ("0 0.5 0.5 0.1", "got 4 values"),
        ("0 0.5 x 0.1 0.1", "not a number"),
        ("0 0.5 0.5 0 0.1", "must be positive"),
        ("0 1.5 0.5 0.1 0.1", "outside the image"),
        ("0 nan 0.5 0.1 0.1", "finite"),
    ],
)
def test_load_yolo_rejects_bad_lines(tmp_path: Path, line: str, message: str) -> None:
    write_yolo(tmp_path, {"a.png": line})
    with pytest.raises(ValueError, match=message):
        dd.load_dataset(tmp_path)


def test_load_yolo_rejects_duplicate_class_names(tmp_path: Path) -> None:
    write_yolo(tmp_path, {"a.png": "0 0.5 0.5 0.1 0.1"}, classes="孔\n孔 \n")
    with pytest.raises(ValueError, match="duplicate class"):
        dd.load_dataset(tmp_path)


def test_drop_unused_classes_keeps_order() -> None:
    ds = dd.drop_unused_classes(make_dataset([[3], [1, 3]], 4))
    assert ds.classes == ["c1", "c3"]
    assert [[o.class_index for o in image.objects] for image in ds.images] == [[1], [0, 1]]
    assert "dropped 2 class(es)" in ds.notes[-1]
    assert dd.drop_unused_classes(ds) is ds


def test_align_classes_matches_by_name() -> None:
    ds = make_dataset([[0], [1]], 2)
    aligned = dd.align_classes(ds, ["c1", "x", "c0"])
    assert [image.objects[0].class_index for image in aligned.images] == [2, 0]
    with pytest.raises(ValueError, match="c1"):
        dd.align_classes(ds, ["c0"])


def test_split_is_repeatable_and_covers_every_class() -> None:
    per_image = [[0]] * 40 + [[1]] * 10 + [[2, 0]] * 2 + [[]] * 10
    ds = make_dataset(per_image, 3)
    train, val = dd.split_images(ds, 0.2, seed=1)
    assert len(train) + len(val) == len(per_image)
    assert not {i.path for i in train} & {i.path for i in val}
    for part in (train, val):
        assert {o.class_index for image in part for o in image.objects} == {0, 1, 2}
        assert any(not image.objects for image in part)
    assert 10 <= len(val) <= 15
    assert dd.split_images(ds, 0.2, seed=1) == (train, val)
    assert dd.split_images(ds, 0.2, seed=2) != (train, val)


def test_split_errors() -> None:
    with pytest.raises(ValueError, match="'c1' appears in only 1 image"):
        dd.split_images(make_dataset([[0], [0], [1]], 2), 0.2, seed=0)
    with pytest.raises(ValueError, match="val_ratio"):
        dd.split_images(make_dataset([[0], [0]], 1), 1.0, seed=0)
