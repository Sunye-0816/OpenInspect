# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
import pytest

from oi_tools.model_meta import ModelMeta


def make(**kw) -> ModelMeta:
    base = dict(name="demo", task="detect", architecture="rf-detr-l", license="Apache-2.0",
                input_width=640, input_height=640, classes=["scratch", "dent"])
    base.update(kw)
    return ModelMeta(**base)


def test_roundtrip(tmp_path):
    p = tmp_path / "model.json"
    make().save(p)
    assert ModelMeta.load(p) == make()


def test_rejects_low_opset():
    with pytest.raises(ValueError):
        make(onnx_opset=13).validate()


def test_detect_needs_classes():
    with pytest.raises(ValueError):
        make(classes=[]).validate()


def test_anomaly_without_classes_ok():
    make(task="anomaly", architecture="dinomaly2-l", classes=[]).validate()
