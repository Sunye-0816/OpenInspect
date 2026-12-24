# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""oi_tools.train_rfdetr 的测试：参数、划分、写数据集、报告；不训练，写图的测试要装 cv2、torch。"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path
from types import ModuleType, SimpleNamespace
from typing import Any

import pytest

from oi_tools import train_rfdetr as tr
from oi_tools.detection_data import LabeledImage, LabeledObject
from oi_tools.detection_metrics import ImageMatches

BOX = (0.25, 0.25, 0.75, 0.5)
TRIANGLE = (((0.25, 0.25), (0.75, 0.25), (0.5, 0.5)),)


def parse(tmp_path: Path, *extra: str) -> argparse.Namespace:
    required = ["--data", str(tmp_path / "data"), "--variant", "nano", "--out", str(tmp_path / "o")]
    return tr.build_arg_parser().parse_args([*required, *extra])


def write_yolo(folder: Path, labels: dict[str, str], classes: str = "孔\n划痕\n") -> Path:
    """写一份 YOLO 标注；图片只是空文件，划分时不会打开。"""
    folder.mkdir(parents=True)
    (folder / "classes.txt").write_text(classes, encoding="utf-8")
    for stem, text in labels.items():
        (folder / f"{stem}.png").touch()
        (folder / f"{stem}.txt").write_text(text, encoding="utf-8")
    return folder


def test_import_without_optional_dependencies() -> None:
    code = (
        "import sys\n"
        "for mod in ('rfdetr', 'torch', 'numpy', 'cv2', 'PIL', 'onnx', 'onnxruntime',"
        " 'safetensors', 'huggingface_hub', 'albumentations'):\n"
        "    sys.modules[mod] = None\n"
        "import oi_tools.train_rfdetr as m\n"
        "m.build_arg_parser().format_help()\n"
    )
    subprocess.run([sys.executable, "-c", code], check=True)


def test_defaults_are_valid(tmp_path: Path) -> None:
    args = parse(tmp_path)
    tr.validate_args(args)
    assert args.init == "dinov2" and args.license_expr == "Apache-2.0"


@pytest.mark.parametrize(
    ("extra", "message"),
    [
        (["--variant", "xlarge"], "xlarge"),
        (["--epochs", "0"], "--epochs must be at least 1"),
        (["--batch-size", "0"], "--batch-size must be at least 1"),
        (["--workers", "-1"], "--workers must not be negative"),
        (["--lr", "nan"], "--lr must be a positive number"),
        (["--val-ratio", "1"], r"--val-ratio must be in \(0, 1\)"),
        (["--init", "random", "--backbone-weights", "x"], "only for --init dinov2"),
    ],
)
def test_bad_arguments(tmp_path: Path, extra: list[str], message: str) -> None:
    with pytest.raises(ValueError, match=message):
        tr.validate_args(parse(tmp_path, *extra))


def test_checkpoint_needs_license(tmp_path: Path) -> None:
    checkpoint = tmp_path / "上次.pth"
    with pytest.raises(FileNotFoundError, match="--init checkpoint not found"):
        tr.validate_args(parse(tmp_path, "--init", str(checkpoint)))
    checkpoint.touch()
    with pytest.raises(ValueError, match="--license is required"):
        tr.validate_args(parse(tmp_path, "--init", str(checkpoint)))
    tr.validate_args(parse(tmp_path, "--init", str(checkpoint), "--license", "MIT"))


@pytest.mark.parametrize("name", [*tr.OUTPUT_FILES, tr.WORK_DIR_NAME])
def test_existing_results_are_not_overwritten(tmp_path: Path, name: str) -> None:
    tr.check_output_dir(tmp_path)
    (tmp_path / name).touch()
    with pytest.raises(FileExistsError, match="refusing to overwrite"):
        tr.check_output_dir(tmp_path)


def test_main_reports_errors(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    out = tmp_path / "o"
    assert tr.main(["--data", str(tmp_path / "无"), "--variant", "nano", "--out", str(out)]) == 1
    assert "error: dataset directory not found" in capsys.readouterr().err
    assert not out.exists()


HOLE, SCRATCH = "0 0.5 0.5 0.2 0.2\n", "1 0.5 0.5 0.2 0.2\n"


def test_report_epochs(monkeypatch: pytest.MonkeyPatch) -> None:
    """换成假的 rfdetr 和 Lightning：每批图、每轮练完都告诉调用者，说停就停。"""
    lightning, rfdetr = ModuleType("pytorch_lightning"), ModuleType("rfdetr")
    lightning.Callback = object  # type: ignore[attr-defined]
    training = ModuleType("rfdetr.training")

    def build_trainer(config: str, extra_callbacks: list[Any] = []) -> list[Any]:  # noqa: B006
        assert config == "config"
        return extra_callbacks

    training.build_trainer = build_trainer  # type: ignore[attr-defined]
    rfdetr.training = training  # type: ignore[attr-defined]
    for module in (lightning, rfdetr, training):
        monkeypatch.setitem(sys.modules, module.__name__, module)

    class Hooks(tr.TrainingHooks):
        def __init__(self) -> None:
            self.seen: list[Any] = []

        def training(self, *args: Any) -> None:
            self.seen.append(args)

        def epoch_finished(self, *args: Any) -> None:
            self.seen.append(args)

        def should_stop(self) -> bool:
            return len(self.seen) >= 2

    hooks = Hooks()
    trainer = SimpleNamespace(
        current_epoch=2,
        max_epochs=10,
        num_training_batches=4,
        should_stop=False,
        callback_metrics={"train/loss": 9.5},
    )
    with tr._report_epochs(hooks) as finished:
        (callback,) = training.build_trainer("config")
        callback.on_train_batch_end(trainer, None, None, None, 0)
        assert not trainer.should_stop
        callback.on_train_batch_end(trainer, None, None, None, 1)
        assert trainer.should_stop
        callback.on_train_epoch_end(trainer, None)
    assert hooks.seen == [(3, 10, 0.25), (3, 10, 0.5), (3, 9.5, None)]
    assert finished == [3]
    assert training.build_trainer is build_trainer


def test_prepare_split(tmp_path: Path) -> None:
    labels = {"a": HOLE, "b": HOLE, "c": HOLE, "d": HOLE, "e": HOLE}
    data = write_yolo(tmp_path / "data", labels)
    classes, train, val, notes, source = tr.prepare_split(data, None, 0.2, 0, need_polygons=False)
    assert classes == ["孔"] and source is None
    assert (len(train), len(val)) == (4, 1)
    assert notes == [
        "dropped 1 class(es) without any object: 划痕",
        "no images without objects in the validation set; "
        "false alarms on good parts are not measured",
    ]
    with pytest.raises(ValueError, match="segmentation needs a polygon for every object"):
        tr.prepare_split(data, None, 0.2, 0, need_polygons=True)


def test_prepare_split_with_separate_validation(tmp_path: Path) -> None:
    data = write_yolo(tmp_path / "data", {"a": HOLE, "b": SCRATCH})
    # 验证集的类别顺序不同，要按名字对上。
    val_dir = write_yolo(tmp_path / "val", {"c": HOLE, "good": ""}, classes="划痕\n孔\n")
    split = tr.prepare_split(data, val_dir, 0.2, 0, need_polygons=False)
    classes, train, val, notes = split[:4]
    assert classes == ["孔", "划痕"]
    assert (len(train), len(val)) == (2, 2)
    assert [o.class_index for image in val for o in image.objects] == [1]
    assert notes == ["validation set has no object of class(es): 孔"]
    assert tr.format_dataset(classes, train, val) == (
        "training: 2 images (0 without objects); 孔 1, 划痕 1\n"
        "validation: 2 images (1 without objects); 孔 0, 划痕 1"
    )
    with pytest.raises(ValueError, match="in both the training and validation set"):
        tr.prepare_split(data, data, 0.2, 0, need_polygons=False)


def test_coco_dict() -> None:
    image = LabeledImage(Path("件.png"), (LabeledObject(1, BOX, TRIANGLE),))
    good = LabeledImage(Path("good.png"), ())
    data = tr.coco_dict(["孔", "划痕"], [("0.png", 200, 100, image), ("1.png", 200, 100, good)])
    assert data["categories"] == [
        {"id": 0, "name": "孔", "supercategory": "none"},
        {"id": 1, "name": "划痕", "supercategory": "none"},
    ]
    assert [i["file_name"] for i in data["images"]] == ["0.png", "1.png"]
    assert data["annotations"] == [
        {
            "id": 1,
            "image_id": 0,
            "category_id": 1,
            "bbox": [50.0, 25.0, 100.0, 25.0],
            "area": 2500.0,
            "iscrowd": 0,
            "segmentation": [[50.0, 25.0, 150.0, 25.0, 100.0, 50.0]],
        }
    ]


def test_augmentation_flip_switch() -> None:
    assert "HorizontalFlip" in tr.augmentation(True)
    assert tr.augmentation(False) and "HorizontalFlip" not in tr.augmentation(False)


def test_report_and_summary() -> None:
    images = [LabeledImage(Path(n), ()) for n in ("好.png", "漏.png")]
    matches = [ImageMatches((0,), (0.9,), ()), ImageMatches((0, 1), (0.8, None), ((0, 0.85),))]
    report = tr.build_report(["孔", "划痕"], images, matches)
    # 0~0.8 之间漏 1 个、误报 1 个；再高会多漏，所以取这一段的中点。
    assert report["suggested_threshold"] == pytest.approx(0.4)
    assert report["problem_images"] == [
        {"image": "漏.png", "missed": ["划痕"], "false_alarms": ["孔"]}
    ]
    json.dumps(report)
    files = Path("数据集") / "files"
    named = [LabeledImage(files / "图" / i.path.name, ()) for i in images]
    located = tr.build_report(["孔", "划痕"], named, matches, ("零件A", files))
    assert located["val_dataset"] == "零件A"
    assert located["problem_images"][0]["path"] == "图/漏.png"
    head = {"model": "m", "train_seconds": 90.0, "val_images": 2}
    text = tr.format_summary({**head, **report}, Path("out"))
    assert "孔: found 2/2, missed 0, false alarms 1" in text
    assert "suggested score_threshold for the flow: 0.40" in text

    report = tr.build_report(["孔"], images[:1], [ImageMatches((0,), (None,), ())])
    assert report["suggested_threshold"] is None and report["threshold"] == 0.5
    assert "no object was found" in tr.format_summary({**head, **report}, Path("out"))


def write_png(path: Path, array: Any) -> Path:
    tr._write_png(path, array)
    return path


def test_write_split_images(tmp_path: Path) -> None:
    np = pytest.importorskip("numpy")
    cv2 = pytest.importorskip("cv2")
    pytest.importorskip("torch")
    image_module = pytest.importorskip("PIL.Image")

    def read(path: Path) -> Any:
        return cv2.imdecode(np.frombuffer(path.read_bytes(), np.uint8), cv2.IMREAD_UNCHANGED)

    source = tmp_path / "原图"
    source.mkdir()
    gray = np.arange(200, dtype=np.uint8).reshape(10, 20)
    bgra = np.dstack([gray, gray + 1, gray + 2, gray])
    exif = image_module.Exif()
    exif[0x0112] = 6
    image_module.fromarray(gray).save(source / "转.jpg", exif=exif)
    images = [
        LabeledImage(write_png(source / "灰.png", gray), (LabeledObject(0, BOX),), (20, 10)),
        LabeledImage(write_png(source / "十六位.png", gray.astype(np.uint16) * 257), ()),
        LabeledImage(write_png(source / "四通道.png", bgra), ()),
        LabeledImage(source / "转.jpg", (), (10, 20)),
    ]

    tr.write_split(["孔"], images, tmp_path / "train", None)
    train = tmp_path / "train"
    names = ["000000.png", "000001.png", "000002.png", "000003.png"]
    data = json.loads((train / "_annotations.coco.json").read_text(encoding="ascii"))
    assert data["categories"][0]["name"] == "孔"
    assert [(i["file_name"], i["width"], i["height"]) for i in data["images"]] == [
        *((name, 20, 10) for name in names[:3]),
        (names[3], 10, 20),
    ]
    assert (train / names[0]).read_bytes() == images[0].path.read_bytes()
    assert np.array_equal(read(train / names[1]), gray)
    assert np.array_equal(read(train / names[2]), bgra[:, :, :3])
    assert read(train / names[3]).shape == (20, 10)

    # 大 JPEG 转成 PNG，rfdetr 才不会缩小解码。
    image_module.new("L", (1300, 1200)).save(source / "大.jpg")
    tr.write_split(["孔"], [LabeledImage(source / "大.jpg", ())], tmp_path / "large", None)
    assert read(tmp_path / "large/000000.png").shape == (1200, 1300)

    # 验证集按 C++ 的预处理缩放到固定大小，标注跟着换算。
    tr.write_split(["孔"], images[:1], tmp_path / "valid", 40)
    data = json.loads((tmp_path / "valid/_annotations.coco.json").read_text(encoding="utf-8"))
    assert (data["images"][0]["width"], data["images"][0]["height"]) == (40, 40)
    assert data["annotations"][0]["bbox"] == [10.0, 10.0, 20.0, 10.0]
    assert read(tmp_path / "valid/000000.png").shape == (40, 40, 3)

    wrong = [LabeledImage(source / "转.jpg", (), (20, 10))]
    with pytest.raises(ValueError, match="made for 20x10 .the photo has an EXIF rotation."):
        tr.write_split(["孔"], wrong, tmp_path / "bad", None)
