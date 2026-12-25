# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""写 Python 算子用的接口：声明、返回值的检查、run_file、报错的行号。"""
from __future__ import annotations

import json
import math
from pathlib import Path
from typing import Any

import numpy as np
import pytest

import openinspect as oi
from openinspect import codec, declare, script


class Everything(oi.Operator):
    """每种类型的端口都有，原样返回。"""

    label = "全都有"
    inputs = [
        oi.Port("image", oi.Image, "图像"),
        oi.Port("region", oi.Region),
        oi.Port("pose", oi.Pose2D),
        oi.Port("anomaly", oi.AnomalyResult),
        oi.Port("poses", list[oi.Pose2D]),
        oi.Port("detections", list[oi.Detection]),
        oi.Port("measurements", list[oi.Measurement]),
        oi.Port("lines", list[oi.Line2D]),
        oi.Port("circles", list[oi.Circle2D]),
        oi.Port("flag", bool),
        oi.Port("count", int),
        oi.Port("value", float),
        oi.Port("text", str),
    ]
    outputs = inputs

    def run(self, **inputs: Any) -> dict[str, Any]:
        return inputs


def everything() -> dict[str, Any]:
    mask = np.zeros((4, 6), np.uint8)
    mask[1:3, 2:5] = 255
    pose = oi.Pose2D(1.5, 2.5, 30.0, scale=1.1, score=0.9, x_mm=3.0, y_mm=4.0, has_physical=True)
    return {
        "image": np.arange(5 * 7 * 3, dtype=np.uint16).reshape(5, 7, 3),
        "region": oi.Region.from_mask(mask),
        "pose": pose,
        "anomaly": oi.AnomalyResult(0.75, np.eye(3, dtype=np.float32)),
        "poses": [pose, oi.Pose2D(math.nan, math.inf)],
        "detections": [
            oi.Detection(
                "划痕",
                oi.Region.from_polygon([(0, 0), (3, 0), (3, 2)]),
                0.5,
                class_id=2,
                mask=mask,
                mask_x=10,
                mask_y=-1,
                contours=[[(0, 0), (1, 1)], []],
                text="A1",
            ),
            oi.Detection(box=oi.Region("rotated_rect", 1.0, 2.0, 3.0, 4.0, -45.0)),
        ],
        "measurements": [
            oi.Measurement("宽", 12.03, "mm", lower=11.9, upper=12.1),
            oi.Measurement("无", math.nan, upper=1.0),
            oi.Measurement("随便", 1.0),
        ],
        "lines": [oi.Line2D((0.0, 1.0), (2.0, 3.0), score=1.0, rms=0.1)],
        "circles": [oi.Circle2D((5.0, 6.0), 7.0, center_mm=(1.0, 2.0), has_physical=True)],
        "flag": True,
        "count": -(2**63),
        "value": 0.1,
        "text": "中文\n第二行",
    }


def same(a: Any, b: Any) -> bool:
    if isinstance(a, np.ndarray) or isinstance(b, np.ndarray):
        return a.dtype == b.dtype and np.array_equal(a, b)
    if isinstance(a, float) and math.isnan(a):
        return isinstance(b, float) and math.isnan(b)
    if isinstance(a, (list, tuple)):
        return len(a) == len(b) and all(same(x, y) for x, y in zip(a, b, strict=True))
    if hasattr(a, "__dataclass_fields__"):
        return type(a) is type(b) and all(
            same(getattr(a, key), getattr(b, key)) for key in a.__dataclass_fields__
        )
    return type(a) is type(b) and a == b


def test_every_type_comes_back_the_same() -> None:
    values = everything()
    result = oi.run_file(Everything, *values.values())
    # 点在返回时变成 N×2 的数组。
    points = values["detections"][0]
    points.box.polygon = np.array(points.box.polygon, np.float64)
    points.contours = [np.array(c, np.float64).reshape(-1, 2) for c in points.contours]
    values["detections"][1].contours = []
    for name, value in values.items():
        assert same(value, result[name]), name


def test_json_is_plain_ascii_without_nan() -> None:
    images = codec.ImageWriter()
    outputs = codec.encode_outputs(Everything, everything(), images)
    text = json.dumps(outputs, allow_nan=False)
    assert text.isascii()
    assert outputs[4][1]["x_px"] == "nan"
    # 每张图从 64 的倍数开始：输入图 210 字节，掩膜、热力图接在后面。
    assert [outputs[i][k]["offset"] for i, k in ((1, "mask"), (3, "heatmap"))] == [256, 320]


def test_describe_uses_the_registry_field_names() -> None:
    class Sample(oi.Operator):
        label = "示例"
        summary = "Sample"
        side_effects = True
        inputs = [oi.Port("image", oi.Image, "图像")]
        outputs = [oi.Port("ok", bool)]
        params = [
            oi.Param("count", 3, "个数", min=0, max=10, unit="个"),
            oi.Param("mode", "a", choices=["a", ("b", "乙")], needs_stop=True),
            oi.Param("ratio", 0.5, description="Ratio", advanced=True),
        ]

        def run(self, image: oi.Image) -> bool:
            return True

    assert declare.describe(Sample) == {
        "label": "示例",
        "summary": "Sample",
        "version": "1.0.0",
        "license": "LicenseRef-User-Script",
        "side_effects": True,
        "inputs": [{"name": "image", "type": "Image", "label": "图像"}],
        "outputs": [{"name": "ok", "type": "bool", "label": ""}],
        "params": [
            {
                "name": "count", "label": "个数", "description": "", "type": "std::int64_t",
                "default": 3, "min": 0.0, "max": 10.0, "unit": "个", "choices": [],
                "advanced": False, "needs_stop": False,
            },
            {
                "name": "mode", "label": "", "description": "", "type": "std::string",
                "default": "a", "unit": "",
                "choices": [{"value": "a", "label": ""}, {"value": "b", "label": "乙"}],
                "advanced": False, "needs_stop": True,
            },
            {
                "name": "ratio", "label": "", "description": "Ratio", "type": "double",
                "default": 0.5, "unit": "", "choices": [], "advanced": True, "needs_stop": False,
            },
        ],
    }  # fmt: skip


HEAD = "import openinspect as oi\nclass A(oi.Operator):\n"
RUN = "    def run(self): pass\n"


@pytest.mark.parametrize(
    ("source", "line", "message"),
    [
        ("x = (\n", 1, "SyntaxError"),
        ("import openinspect as oi\nimport no_such_module\n", 2, "no_such_module"),
        ("x = 1\n", None, "no operator"),
        (HEAD + "    pass\n", 2, "A has no run()"),
        (HEAD + RUN + "class B(oi.Operator):\n" + RUN, 4, "one operator, but there are 2: A, B"),
        (HEAD + "    inputs = [\n        oi.Port('a', dict)]\n" + RUN, 4, "use oi.Image"),
        (HEAD + "    inputs = [oi.Port('2a', int)]\n" + RUN, 3, "'2a' must be letters"),
        (HEAD + "    inputs = [oi.Port('a', int)]\n\n    def run(self, b): pass\n", 5,
         "def run(self, a)"),
        (HEAD + "    outputs = [oi.Port('a', int), oi.Port('a', str)]\n" + RUN, 2, "twice"),
        (HEAD + "    label = 3\n" + RUN, 2, "label must be a string"),
        (HEAD + "    params = [oi.Param('a', 300, min=0, max=9)]\n" + RUN, 3, "between 0 and 9"),
        (HEAD + "    params = [oi.Param('a', 1, min=0)]\n" + RUN, 3, "both min and max"),
        (HEAD + "    params = [oi.Param('a', None)]\n" + RUN, 3, "bool, int, float or str"),
        (HEAD + "    params = [oi.Param('a', 'x', choices=['y'])]\n" + RUN, 3, "not one of"),
        (HEAD + "    params = [oi.Param('run', 1)]\n" + RUN, 2, "same name as A.run"),
        (HEAD + "    params = [oi.Param('timeout_ms', 1)]\n" + RUN, 3, "added by OpenInspect"),
        (HEAD + "    params = [oi.Param('a', '\\udc80')]\n" + RUN, 3, "not valid Unicode"),
        (HEAD + "    params = [oi.Param('a', 'x', choices=['x', ('y', '\\udc80')])]\n" + RUN, 3,
         "choice of parameter"),
        ("import sys\nsys.exit(3)\n", 2, "SystemExit: 3"),
    ],
)
def test_bad_scripts_say_where(source: str, line: int | None, message: str) -> None:
    with pytest.raises(BaseException) as caught:
        script.load("bad", source)
    error = script.explain(caught.value, "bad")
    assert message in error["message"]
    assert error["line"] == line
    assert "openinspect/declare.py" not in error["traceback"]
    # 类写得不对的知道是哪一行，不过没有调用栈可看。
    if line is not None and getattr(caught.value, "line", None) is None:
        assert f'File "bad.py", line {line}' in error["traceback"]


def test_load_ignores_bases_bom_and_a_misleading_file_name() -> None:
    source = (
        "\ufeffimport json\nimport openinspect as oi\n"
        "class Base(oi.Operator):\n    outputs = [oi.Port('n', int)]\n"
        "class Real(Base):\n    def run(self): return len(json.dumps([1]))\n"
    )
    cls = script.load("json", source)
    assert cls.__name__ == "Real"
    assert oi.run_file(cls) == {"n": 3}


def test_errors_inside_run_have_the_source_line() -> None:
    cls = script.load("broken", HEAD + "    def run(self):\n        x = {}\n        x['k']\n")
    with pytest.raises(KeyError) as caught:
        cls().run()
    error = script.explain(caught.value, "broken")
    assert error["message"] == "KeyError: 'k'"
    assert error["line"] == 5
    assert "x['k']" in error["traceback"]


class One(oi.Operator):
    outputs = [oi.Port("out", oi.Image)]
    params = [oi.Param("n", 1, min=0, max=9), oi.Param("x", 0.5)]

    def run(self) -> Any:
        return self.result  # type: ignore[attr-defined]


@pytest.mark.parametrize(
    ("result", "message"),
    [
        (None, "an image (numpy array), not NoneType"),
        ({}, 'did not return "out"'),
        ({"out": np.zeros((2, 2), np.uint8), "more": 1}, '"more", which is not in outputs'),
        (np.zeros((2, 2), np.int32), "uint8, uint16 or float32, not int32"),
        (np.zeros((2, 2, 2), np.uint8), "height x width"),
        (np.zeros((0, 2), np.uint8), "empty image"),
    ],
)
def test_bad_results(monkeypatch: pytest.MonkeyPatch, result: Any, message: str) -> None:
    monkeypatch.setattr(One, "result", result, raising=False)
    with pytest.raises(oi.ScriptError) as caught:
        oi.run_file(One)
    assert message in str(caught.value)


@pytest.mark.parametrize(
    ("type_name", "value", "message"),
    [
        ("std::int64_t", 1.5, "an integer, not float"),
        ("std::int64_t", 2**63, "too large"),
        ("double", "1", "a number, not str"),
        ("bool", 1, "True or False, not int"),
        ("std::string", b"a", "a string, not bytes"),
        ("Pose2D", (1, 2), "an oi.Pose2D, not tuple"),
        ("std::vector<Pose2D>", oi.Pose2D(), "a list, not Pose2D"),
        ("std::vector<Detection>", [oi.Detection(), oi.Detection(class_name=None)],  # type: ignore
         "out[1].class_name must be a string"),
        ("std::vector<Detection>", [oi.Detection(contours=[np.zeros((3, 3))])],
         "out[0].contours[0] must be points (N x 2), its shape is (3, 3)"),
        ("std::vector<Measurement>", [oi.Measurement("a", 1, verdict="ok")], "not 'ok'"),
        ("Region", oi.Region("circle"), "rect, rotated_rect, polygon, mask"),
        ("Region", oi.Region.from_mask(np.zeros((2, 2), np.float32)), "bool or uint8"),
    ],
)
def test_bad_values(type_name: str, value: Any, message: str) -> None:
    with pytest.raises(oi.ScriptError) as caught:
        codec.encode_value(type_name, value, "out", codec.ImageWriter())
    assert message in str(caught.value)


def test_images_are_converted_when_it_is_clear_how(monkeypatch: pytest.MonkeyPatch) -> None:
    def output(result: Any) -> np.ndarray:
        monkeypatch.setattr(One, "result", result, raising=False)
        return oi.run_file(One)["out"]

    assert output(np.array([[True, False]])).tolist() == [[255, 0]]
    assert output(np.array([[0.5, 2.0]])).dtype == np.float32
    assert output(np.zeros((2, 3, 1), np.uint8)).shape == (2, 3)
    # 切出来的、转过方向的不连续，照样对。
    image = np.arange(24, dtype=np.uint8).reshape(4, 6)
    assert np.array_equal(output(image[1:3, ::-2]), image[1:3, ::-2])
    assert np.array_equal(output(image.T), image.T)


def test_params_are_checked_and_set_before_init() -> None:
    class Sum(oi.Operator):
        outputs = [oi.Port("sum", float)]
        params = One.params

        def init(self) -> None:
            self.total = self.n + self.x

        def run(self) -> float:
            return self.total

    assert oi.run_file(Sum) == {"sum": 1.5}
    assert oi.run_file(Sum, n=2, x=3) == {"sum": 5.0}
    for bad, message in (
        ({"n": 10}, "between 0 and 9"),
        ({"n": 1.0}, "is a int, got float"),
        ({"n": True}, "got bool"),
        ({"x": math.nan}, "finite"),
        ({"y": 1}, 'no parameter "y"'),
    ):
        with pytest.raises(oi.ScriptError) as caught:
            oi.run_file(Sum, **bad)
        assert message in str(caught.value)
    with pytest.raises(oi.ScriptError):
        oi.run_file(Sum, "extra.png")


def test_input_images_are_read_only() -> None:
    class Writes(oi.Operator):
        inputs = [oi.Port("image", oi.Image)]

        def run(self, image: np.ndarray) -> None:
            image[0, 0] = 1

    with pytest.raises(ValueError, match="read-only"):
        oi.run_file(Writes, np.zeros((2, 2), np.uint8))


def test_run_file_reads_images(tmp_path: Path) -> None:
    cv2 = pytest.importorskip("cv2")

    class Size(oi.Operator):
        inputs = [oi.Port("image", oi.Image)]
        outputs = [oi.Port("size", str)]

        def run(self, image: np.ndarray) -> str:
            return f"{image.shape} {image.dtype}"

    path = tmp_path / "图.png"
    path.write_bytes(cv2.imencode(".png", np.zeros((3, 4), np.uint16))[1].tobytes())
    assert oi.run_file(Size, path) == {"size": "(3, 4) uint16"}
    path.write_bytes(b"not an image")
    with pytest.raises(oi.ScriptError, match="not an image"):
        oi.run_file(Size, str(path))


def test_measurement_verdict() -> None:
    assert oi.Measurement("a", 1.0).verdict == "unknown"
    assert oi.Measurement("a", 1.0, lower=1).verdict == "pass"
    assert oi.Measurement("a", 1.0, lower=0, upper=0.9).verdict == "fail"
    assert oi.Measurement("a", math.nan, upper=2).verdict == "fail"
    assert oi.Measurement("a", 5.0, upper=2, verdict=True).verdict == "pass"


def test_regions() -> None:
    region = oi.Region.from_xywh(10, 20, 5, 6)
    assert (region.cx, region.cy) == (12.0, 22.5)
    assert region.to_xywh() == (10, 20, 5, 6)
    assert oi.Region.from_xywh(1, 2, 3, 4).crop(np.zeros((5, 3))).shape == (3, 2)
    assert oi.Region.from_xywh(-9, 0, 3, 4).crop(np.zeros((5, 3))).shape == (4, 0)
    turned = oi.Region.from_rotated_rect(((50.0, 40.0), (20.0, 10.0), 90.0))
    assert turned.angle_deg == -90.0
    assert turned.to_xywh() == (45, 30, 11, 21)
    assert oi.Region.from_polygon([(1, 2), (4, 2), (4, 9)]).to_xywh() == (1, 2, 4, 8)
    mask = np.zeros((9, 9), bool)
    mask[2:4, 5:8] = True
    assert oi.Region.from_mask(mask).to_xywh() == (5, 2, 3, 2)
    assert oi.Region.from_mask(np.zeros((9, 9), bool)).to_xywh() == (0, 0, 0, 0)
