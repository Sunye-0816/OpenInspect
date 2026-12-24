# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
import json
from pathlib import Path

import pytest

from oi_tools.model_meta import SCHEMA_VERSION, ModelMeta

# C++ 端的 tests/core/test_model_meta.cpp 也读这份样例，保证两边解析结果一致。
SAMPLE = Path(__file__).resolve().parents[2] / "tests" / "data" / "model_meta" / \
    "rf-detr-medium-coco.json"
# 随程序带的 PP-OCRv6 的 model.json。
OCR_MODELS = Path(__file__).resolve().parents[2] / "third_party" / "pp-ocrv6"


def make(**kw) -> ModelMeta:
    base = dict(name="demo", task="detect", architecture="rf-detr-l", license="Apache-2.0",
                input_width=640, input_height=640, classes=["scratch", "dent"])
    base.update(kw)
    return ModelMeta(**base)


def sample_dict() -> dict:
    return json.loads(SAMPLE.read_text(encoding="utf-8"))


def test_roundtrip(tmp_path):
    p = tmp_path / "model.json"
    make().save(p)
    assert ModelMeta.load(p) == make()


def test_shared_sample(tmp_path):
    meta = ModelMeta.load(SAMPLE)
    assert meta.schema_version == SCHEMA_VERSION == 2
    assert (meta.input_width, meta.input_height, meta.input_channels) == (576, 576, 3)
    assert (meta.color, meta.resize, meta.max_detections) == ("rgb", "stretch", 300)
    # COCO 预训练模型的类别槽位就是 COCO 的类别 ID（1~90，中间有空号），槽位 0 不用。
    assert len(meta.classes) == 91
    assert meta.classes[0] == "" and meta.classes[12] == ""
    assert meta.classes[1] == "person" and meta.classes[90] == "toothbrush"
    out = tmp_path / "model.json"
    meta.save(out)
    assert json.loads(out.read_text(encoding="utf-8")) == sample_dict()


def test_evaluation_only_is_written_only_when_true(tmp_path):
    p = tmp_path / "model.json"
    make().save(p)
    assert "evaluation_only" not in json.loads(p.read_text(encoding="utf-8"))
    assert ModelMeta.load(p).evaluation_only is False
    make(evaluation_only=True).save(p)
    assert json.loads(p.read_text(encoding="utf-8"))["evaluation_only"] is True
    assert ModelMeta.load(p).evaluation_only is True


def test_load_accepts_bom(tmp_path):
    p = tmp_path / "model.json"
    p.write_text(SAMPLE.read_text(encoding="utf-8"), encoding="utf-8-sig")
    assert ModelMeta.load(p) == ModelMeta.load(SAMPLE)


def test_rejects_low_opset():
    with pytest.raises(ValueError):
        make(onnx_opset=13).validate()


def test_detect_needs_classes():
    with pytest.raises(ValueError):
        make(classes=[]).validate()
    with pytest.raises(ValueError, match="non-empty class name"):
        make(classes=["", ""]).validate()


def test_anomaly_without_classes_ok():
    make(task="anomaly", architecture="dinomaly2-l", classes=[]).validate()


def test_gray_model():
    make(input_channels=1, color="gray", mean=[0.5], std=[0.25]).validate()
    with pytest.raises(ValueError, match="needs input_channels = 1"):
        make(color="gray").validate()


@pytest.mark.parametrize("change, message", [
    (dict(color="rgba"), "color must be one of"),
    (dict(resize="letterbox"), "needs resize 'stretch'"),
    (dict(mean=[0.5, 0.5]), "mean/std length"),
    (dict(std=[0.2, 0.0, 0.2]), "std values must be positive"),
    (dict(input_width=0), "input_width must be an integer"),
    (dict(input_height=True), "input_height must be an integer"),
    (dict(max_detections=-1), "max_detections must be an integer"),
    (dict(name=""), "name must not be empty"),
    (dict(license=""), "license is required"),
    (dict(task="track"), "task must be one of"),
    (dict(classes=[1, 2]), "classes must be a list of strings"),
    (dict(evaluation_only=1), "evaluation_only must be true or false"),
])
def test_rejects_invalid_fields(change, message):
    with pytest.raises(ValueError, match=message):
        make(**change).validate()


def make_text(task: str, **kw) -> ModelMeta:
    base = dict(task="text_detect", resize="keep_ratio", classes=["text"], onnx_opset=11) \
        if task == "text_detect" else \
        dict(task="text_recognize", resize="fit_height", classes=["", "A", "中", " "],
             onnx_opset=11)
    return make(**{**base, **kw})


def test_text_models(tmp_path):
    for task in ("text_detect", "text_recognize"):
        meta = make_text(task)
        meta.save(tmp_path / "model.json")
        assert ModelMeta.load(tmp_path / "model.json") == meta


@pytest.mark.parametrize("task, change, message", [
    ("text_detect", dict(resize="stretch"), "needs resize 'keep_ratio'"),
    ("text_detect", dict(resize="fit_height"), "needs resize 'keep_ratio'"),
    ("text_detect", dict(onnx_opset=10), "opset must be >= 11"),
    ("text_recognize", dict(resize="keep_ratio"), "needs resize 'fit_height'"),
    ("text_recognize", dict(classes=["A", "B"]), "CTC blank"),
    ("text_recognize", dict(classes=[""]), "non-empty class name"),
])
def test_rejects_invalid_text_models(task, change, message):
    with pytest.raises(ValueError, match=message):
        make_text(task, **change).validate()


@pytest.mark.parametrize("tier, chars", [("tiny", 6906), ("small", 18710), ("medium", 18710)])
def test_bundled_ocr_models(tier, chars):
    det = ModelMeta.load(OCR_MODELS / f"PP-OCRv6_{tier}_det" / "model.json")
    assert (det.task, det.color, det.license) == ("text_detect", "bgr", "Apache-2.0")
    rec = ModelMeta.load(OCR_MODELS / f"PP-OCRv6_{tier}_rec" / "model.json")
    assert (rec.task, rec.color, rec.input_height) == ("text_recognize", "bgr", 48)
    # 槽位 0 是 CTC 的空白，最后一个是空格，每个槽位一个字，不重复。
    assert len(rec.classes) == chars
    assert rec.classes[0] == "" and rec.classes[-1] == " "
    assert all(len(c) == 1 for c in rec.classes[1:])
    assert len(set(rec.classes)) == chars


def test_from_dict_checks_keys_and_version():
    data = sample_dict()
    with pytest.raises(ValueError, match="unknown key"):
        ModelMeta.from_dict({**data, "colour": "rgb"})
    with pytest.raises(ValueError, match="unsupported schema_version 1"):
        ModelMeta.from_dict({**data, "schema_version": 1})
    without_version = {k: v for k, v in data.items() if k != "schema_version"}
    with pytest.raises(ValueError, match="schema_version"):
        ModelMeta.from_dict(without_version)
    without_name = {k: v for k, v in data.items() if k != "name"}
    with pytest.raises(ValueError, match="'name'"):
        ModelMeta.from_dict(without_name)
    with pytest.raises(ValueError, match="JSON object"):
        ModelMeta.from_dict([data])
