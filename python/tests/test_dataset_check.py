# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""oi_tools.dataset_check 的测试。没装 Pillow 时读图换成假的，按文件里写的宽、高算。"""
from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from oi_tools import dataset_check as dc
from oi_tools.detection_data import DetectionDataset, LabeledImage, LabelError, load_coco


@pytest.fixture(autouse=True)
def fake_images(monkeypatch: pytest.MonkeyPatch) -> None:
    """图片文件里写“宽x高”，写别的当成坏图。"""

    def read(path: Path) -> tuple[int, int]:
        try:
            width, height = path.read_text().split("x")
        except ValueError:
            raise LabelError("bad_image", f"{path.name}: cannot read the image", path) from None
        return int(width), int(height)

    monkeypatch.setattr(dc, "read_image_size", read)


def write(root: Path, files: dict[str, str]) -> Path:
    for name, text in files.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    return root


def check(root: Path, coco: Path | None = None) -> dict[str, Any]:
    return dc.check_labeled(root, coco or root.parent / "coco", lambda done, total: None)


def places(result: dict[str, Any]) -> list[tuple[str, str | None, int | None]]:
    return [(p["code"], p["file"], p["line"]) for p in result["problems"]]


def yolo(labels: dict[str, str], size: str = "200x100") -> dict[str, str]:
    files = {"labels/classes.txt": "划痕\n压伤\n用不到\n"}
    for stem, text in labels.items():
        files[f"images/{stem}.png"] = size
        files[f"labels/{stem}.txt"] = text
    return files


SCRATCH, DENT = "0 0.5 0.5 0.2 0.2\n", "1 0.3 0.3 0.1 0.1\n"
GOOD_LABELS = {"1": SCRATCH * 2, "2": SCRATCH, "3": DENT, "4": SCRATCH + DENT, "5": ""}


def test_good_dataset_is_summarized_and_written_as_coco(tmp_path: Path) -> None:
    root = write(tmp_path / "files", {**yolo(GOOD_LABELS), "images/没标的.png": "200x100"})
    seen: list[tuple[int, int]] = []
    result = dc.check_labeled(root, tmp_path / "coco", lambda *n: seen.append(n))
    assert result == {
        "ok": True,
        "summary": {
            "images": 5,
            "good_images": 1,
            "skipped_images": 1,
            "has_polygons": False,
            "classes": [
                {"name": "划痕", "objects": 4, "images": 3},
                {"name": "压伤", "objects": 2, "images": 2},
            ],
        },
        "problem_count": 0,
        "problems": [],
    }
    assert seen == [(n, 5) for n in range(1, 6)]
    # 训练时读的是这一份，图片还在原来的地方。
    dataset = load_coco(tmp_path / "coco" / dc.COCO_FILE, root)
    assert dataset.classes == ["划痕", "压伤"]
    assert dataset.images[0].path == root / "images" / "1.png"
    assert dataset.images[0].declared_size == (200, 100)
    assert dataset.images[0].objects[0].box == pytest.approx((0.4, 0.4, 0.6, 0.6))
    assert dataset.images[4].objects == ()


def test_every_problem_is_listed_with_its_place(tmp_path: Path) -> None:
    files = yolo({**GOOD_LABELS, "6": "0 0.5 0.5 0.2\n\n7 0.5 0.5 0.1 0.1\n0 x 0.5 0.1 0.1\n"})
    files["labels/2.txt"] = "0 0.99 0.5 0.2 0.2\n1 0.5 0.5 0 0.2\n"
    files["images/3.png"] = "坏图"
    result = check(write(tmp_path / "files", files))
    assert places(result) == [
        ("box_outside_image", "labels/2.txt", 1),
        ("bad_box", "labels/2.txt", 2),
        ("bad_label_file", "labels/6.txt", 1),
        ("bad_class", "labels/6.txt", 3),
        ("bad_label_file", "labels/6.txt", 4),
        ("bad_image", "images/3.png", None),
    ]
    assert not result["ok"] and result["problem_count"] == 6
    assert result["summary"]["images"] == 6
    assert not (tmp_path / "coco").exists()


def coco(images: list[Any], annotations: list[Any]) -> str:
    categories = [{"id": 1, "name": "孔"}]
    return json.dumps({"images": images, "annotations": annotations, "categories": categories})


def test_coco_problems_name_the_image(tmp_path: Path) -> None:
    images = [
        {"id": n, "file_name": f"images/{n}.png", "width": 200, "height": 100} for n in range(1, 6)
    ]
    boxes = [[0, 0, 10, 10], [0, 0, 10, 10], [190, 0, 40, 5], ["a", 0, 1, 1], [0, 0, 10, 10]]
    annotations = [
        {"id": n, "image_id": n, "category_id": 1, "bbox": box} for n, box in enumerate(boxes, 1)
    ]
    annotations.append({"id": 6, "image_id": 9, "category_id": 1, "bbox": [0, 0, 1, 1]})
    files = {f"images/{n}.png": "200x100" for n in (1, 3, 4)}
    files["images/5.png"] = "100x200"
    files["result.json"] = coco(images, annotations)
    assert places(check(write(tmp_path / "files", files))) == [
        ("missing_image", "images/2.png", None),
        ("box_outside_image", "images/3.png", None),
        ("bad_box", "images/4.png", None),
        ("bad_label_file", "result.json", None),
        ("size_mismatch", "images/5.png", None),
    ]


def coco_of(names: list[str]) -> str:
    images = [
        {"id": n, "file_name": name, "width": 200, "height": 100} for n, name in enumerate(names)
    ]
    boxes = [
        {"id": n, "image_id": n, "category_id": 1, "bbox": [0, 0, 9, 9]} for n in range(len(names))
    ]
    return coco(images, boxes)


@pytest.mark.parametrize("folder", ["{old}/", "../../old/", "images/../images/", "D:\\old\\"])
def test_coco_images_are_looked_up_inside_the_dataset(tmp_path: Path, folder: str) -> None:
    """标注软件写的路径指到数据集外面，那边也真有同名的图：还是用数据集里的。"""
    names = [f"{n}.png" for n in range(1, 6)]
    write(tmp_path / "old", dict.fromkeys(names, "10x10"))
    prefix = folder.format(old=(tmp_path / "old").as_posix())
    files = {f"images/{name}": "200x100" for name in names}
    files["annotations.json"] = coco_of([prefix + name for name in names])
    result = check(write(tmp_path / "data" / "files", files), tmp_path / "coco")
    assert (result["ok"], result["problems"]) == (True, [])
    written = json.loads((tmp_path / "coco" / dc.COCO_FILE).read_text(encoding="utf-8"))
    assert [image["file_name"] for image in written["images"]] == [f"images/{n}" for n in names]


def test_coco_entries_for_the_same_image_are_reported(tmp_path: Path) -> None:
    files = {f"images/{n}.png": "200x100" for n in (1, 2, 3)}
    files["annotations.json"] = coco_of(["cam1/1.png", "cam2/1.png", "2.png", "3.png"])
    result = check(write(tmp_path / "files", files))
    assert places(result) == [("bad_label_file", "annotations.json", None)]
    assert "images/1.png" in result["problems"][0]["message"]


def test_written_file_names_are_those_on_disk(tmp_path: Path) -> None:
    """Windows 不分大小写：标注里写 a.PNG 也打得开 A.png，写出来的要是真的文件名。"""
    root = write(tmp_path / "files", {"images/件A.png": "200x100"})
    image = LabeledImage(root / "Images" / "件a.PNG", ())
    dc._write_coco(DetectionDataset(["孔"], [image]), [(200, 100)], root, tmp_path / "coco")
    written = json.loads((tmp_path / "coco" / dc.COCO_FILE).read_text(encoding="utf-8"))
    assert written["images"][0]["file_name"] == "images/件A.png"


@pytest.mark.parametrize(
    ("files", "problems"),
    [
        ({"a.png": "1x1"}, [("no_labels", None, None)]),
        ({"a.png": "1x1", "a.txt": "", "classes.txt": "孔"}, [("no_objects", None, None)]),
        ({"a.png": "1x1", "a.txt": "x", "classes.txt": "孔"}, [("bad_label_file", "a.txt", 1)]),
        ({"classes.txt": "孔\n孔"}, [("bad_class", "classes.txt", None)]),
        ({"result.json": '{"images": [\n}'}, [("bad_label_file", "result.json", 2)]),
        ({"result.json": "[]"}, [("bad_label_file", "result.json", None)]),
        ({"result.json": '{"images": [1]}'}, [("bad_label_file", "result.json", None)]),
        (
            {"result.json": coco([], []), "annotations.json": coco([], [])},
            [("bad_label_file", "result.json", None)],
        ),
        (yolo({**GOOD_LABELS, "3": "", "4": SCRATCH, "6": DENT}), [("too_few_images", None, None)]),
        (yolo({"1": SCRATCH + DENT, "2": SCRATCH + DENT}), []),
    ],
)
def test_problems_of_the_whole_dataset(
    tmp_path: Path, files: dict[str, str], problems: list[tuple[str, str | None, int | None]]
) -> None:
    result = check(write(tmp_path / "files", files))
    assert places(result) == problems
    assert result["ok"] == (not problems)


def test_problem_list_is_limited(tmp_path: Path) -> None:
    labels = {"1": "x\n" * 150, "2": SCRATCH, "3": SCRATCH}
    result = check(write(tmp_path / "files", yolo(labels)))
    assert len(result["problems"]) == dc.MAX_PROBLEMS and result["problem_count"] == 150


def test_good_and_defect_images(tmp_path: Path) -> None:
    files = {f"good/{n}.png": "8x8" for n in range(10)}
    root = write(tmp_path / "files", {**files, "defect/a.png": "8x8"})
    result = dc.check_good_defect(root, lambda done, total: None)
    assert result["ok"]
    assert result["summary"] == {"images": 11, "good_images": 10, "defect_images": 1}

    (root / "good" / "3.png").unlink()
    (root / "defect" / "a.png").write_text("坏图", encoding="utf-8")
    result = dc.check_good_defect(root, lambda done, total: None)
    assert places(result) == [("bad_image", "defect/a.png", None), ("too_few_images", None, None)]


class TestRealImages:
    """真的读图，要装 Pillow。"""

    @pytest.fixture(autouse=True)
    def real_images(self, fake_images: None, monkeypatch: pytest.MonkeyPatch) -> None:
        pytest.importorskip("PIL")
        monkeypatch.undo()

    def test_exif_rotation(self, tmp_path: Path) -> None:
        from PIL import Image

        image = Image.new("RGB", (40, 30))
        exif = Image.Exif()
        exif[0x0112] = 6
        image.save(tmp_path / "照片.jpg", exif=exif)
        assert dc.read_image_size(tmp_path / "照片.jpg") == (30, 40)

    def test_truncated_and_foreign_files(self, tmp_path: Path) -> None:
        from PIL import Image

        path = tmp_path / "a.png"
        Image.effect_noise((64, 64), 50).save(path)
        assert dc.read_image_size(path) == (64, 64)
        path.write_bytes(path.read_bytes()[:-1500])
        for text in (None, "不是图"):
            if text is not None:
                path.write_text(text, encoding="utf-8")
            with pytest.raises(LabelError) as caught:
                dc.read_image_size(path)
            assert caught.value.code == "bad_image" and caught.value.file == path
