# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""界面里新建 Python 算子的几个模板（ui/src/templates）：声明没错，彩色、黑白的图都能跑，结果对。"""
from __future__ import annotations

from pathlib import Path

import numpy as np
import pytest

from openinspect import Operator, run_file
from openinspect.declare import describe
from openinspect.script import load

cv2 = pytest.importorskip("cv2")

TEMPLATES = Path(__file__).resolve().parents[2] / "ui" / "src" / "templates"


def template(name: str) -> type[Operator]:
    source = (TEMPLATES / f"{name}.py").read_text(encoding="utf-8")
    operator = load(name, source)
    info = describe(operator)
    assert info["label"] and info["summary"]
    # 界面去掉开头的版权两行再给用户，剩下的照样能用。
    assert describe(load(name, source.split("\n", 2)[2])) == info
    return operator


def test_every_template_is_covered():
    assert {p.stem for p in TEMPLATES.glob("*.py")} == {
        "find_spots",
        "measure_size",
        "process_image",
    }


@pytest.mark.parametrize("color", [False, True])
def test_find_spots(color: bool):
    image = np.full((200, 300), 200, np.uint8)
    cv2.rectangle(image, (42, 52), (58, 60), 30, -1)
    cv2.rectangle(image, (200, 100), (219, 109), 40, -1)
    image[10, 10] = 0  # 噪点，不算
    if color:
        image = cv2.cvtColor(image, cv2.COLOR_GRAY2BGR)
    result = run_file(template("find_spots"), image, max_count=1)
    boxes = sorted(spot.box.to_xywh() for spot in result["detections"])
    assert boxes == [(42, 52, 17, 9), (200, 100, 20, 10)]
    (count,) = result["measurements"]
    assert (count.value, count.verdict) == (2, "fail")
    assert run_file(template("find_spots"), image, max_count=2)["measurements"][0].verdict == "pass"


@pytest.mark.parametrize("color", [False, True])
def test_measure_size(color: bool):
    image = np.full((300, 400), 20, np.uint8)
    corners = cv2.boxPoints(((200, 150), (180, 60), 30))
    cv2.fillPoly(image, [np.round(corners).astype(np.int32)], 220)
    if color:
        image = cv2.cvtColor(image, cv2.COLOR_GRAY2BGR)
    measure = template("measure_size")
    length, width = run_file(measure, image)["measurements"]
    assert (length.value, width.value) == pytest.approx((180, 60), abs=1.5)
    assert length.unit == "px" and length.verdict == "pass"
    result = run_file(measure, 255 - image, part_is="dark", mm_per_px=0.1, max_length=17.0)
    length, width = result["measurements"]
    assert (length.value, width.value) == pytest.approx((18, 6), abs=0.15)
    assert (length.unit, length.verdict, width.verdict) == ("mm", "fail", "pass")
    assert (result["part"].cx, result["part"].cy) == pytest.approx((200, 150), abs=1)
    with pytest.raises(ValueError, match="零件"):
        run_file(measure, np.zeros((20, 20), np.uint8))


def test_process_image():
    slope = np.tile(np.linspace(60, 200, 400, dtype=np.uint8), (300, 1))
    slope[150, 200] = 0
    result = run_file(template("process_image"), slope)["image"]
    assert result.shape == slope.shape and result.dtype == np.uint8
    inside = result[:, 60:-60]
    assert abs(int(np.median(inside)) - 128) <= 1 and inside.max() - np.median(inside) <= 3
    assert result[150, 200] < 20
