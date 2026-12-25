# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""端口的值和 JSON 互相转换，图像放在另外的一块内存里。

写法（C++ 那边在 apps/python_host/）：
- bool、整数、小数、字符串照原样；不是有限数的小数写成字符串 "nan"、"inf"、"-inf"。
- 图像：{"offset", "width", "height", "channels", "depth"}，depth 是 "u8"、"u16"、"f32"，offset 是在
  那块内存里从第几个字节起，一行接一行没有空隙。没有图的地方写 null。
- 别的类型是对象，字段名同 core/include/oi/types.h，枚举写成小写的名字，如 "rotated_rect"、"pass"；
  一个点是 [x, y]，一串点是 [x, y, x, y, ...]。
"""
from __future__ import annotations

import math
import operator
import weakref
from collections.abc import Callable, Mapping, Sequence
from typing import Any

import numpy as np

from openinspect.declare import Operator, ScriptError
from openinspect.values import (
    AnomalyResult,
    Circle2D,
    Detection,
    Line2D,
    Measurement,
    Pose2D,
    Region,
)

_DEPTHS = {"u8": np.dtype(np.uint8), "u16": np.dtype(np.uint16), "f32": np.dtype(np.float32)}
_DEPTH_NAMES = {dtype: name for name, dtype in _DEPTHS.items()}
_ALIGN = 64  # 每张图从 64 的倍数开始
_KINDS = ("rect", "rotated_rect", "polygon", "mask")
_VERDICTS = ("unknown", "pass", "fail")
_INT32 = range(-(2**31), 2**31)
_INT64 = range(-(2**63), 2**63)


class ImageReader:
    """从一块内存里取图，不拷贝；取出来的图只读。"""

    def __init__(self, buffer: Any) -> None:
        self._buffer = buffer
        self._roots: list[weakref.ref[np.ndarray]] = []

    def read(self, spec: Mapping[str, Any] | None) -> np.ndarray | None:
        if spec is None:
            return None
        height, width, channels = spec["height"], spec["width"], spec["channels"]
        root = np.frombuffer(
            self._buffer, _DEPTHS[spec["depth"]], height * width * channels, spec["offset"]
        )
        root.flags.writeable = False
        self._roots.append(weakref.ref(root))
        return root.reshape((height, width) if channels == 1 else (height, width, channels))

    def kept(self) -> bool:
        """脚本是不是还留着哪张图，或者图的一部分。

        由一个数组切出来的、变形出来的、转给别的库的，numpy 都让它们引用最外面那个（root），所以
        root 没了才是真的没人用了。
        """
        return any(root() is not None for root in self._roots)


class ImageWriter:
    """记下要送出去的图，排好位置，最后一起写进一块内存。"""

    def __init__(self) -> None:
        self._images: list[tuple[int, np.ndarray]] = []
        self.size = 0  # 一共要多少字节

    def add(self, image: np.ndarray) -> dict[str, Any]:
        offset = -(-self.size // _ALIGN) * _ALIGN
        self._images.append((offset, image))
        self.size = offset + image.nbytes
        return {
            "offset": offset,
            "width": image.shape[1],
            "height": image.shape[0],
            "channels": image.shape[2] if image.ndim == 3 else 1,
            "depth": _DEPTH_NAMES[image.dtype],
        }

    def write(self, buffer: Any) -> None:
        for offset, image in self._images:
            np.copyto(np.ndarray(image.shape, image.dtype, buffer, offset), image)


# 读：从 JSON 到脚本拿到的值。


def _to_float(value: Any) -> float:
    return float(value)  # "nan"、"inf"、"-inf" 也认


def _to_point(value: Sequence[Any]) -> tuple[float, float]:
    return _to_float(value[0]), _to_float(value[1])


def _to_points(value: Sequence[Any]) -> np.ndarray:
    return np.array([_to_float(v) for v in value], np.float64).reshape(-1, 2)


def _to_region(j: Mapping[str, Any], images: ImageReader) -> Region:
    kind = j["kind"]
    return Region(
        kind,
        _to_float(j["cx"]),
        _to_float(j["cy"]),
        _to_float(j["width"]),
        _to_float(j["height"]),
        _to_float(j["angle_deg"]),
        _to_points(j["polygon"]) if kind == "polygon" else None,
        images.read(j["mask"]),
    )


def _to_pose(j: Mapping[str, Any], _images: ImageReader) -> Pose2D:
    return Pose2D(
        _to_float(j["x_px"]),
        _to_float(j["y_px"]),
        _to_float(j["angle_deg"]),
        scale=_to_float(j["scale"]),
        score=_to_float(j["score"]),
        x_mm=_to_float(j["x_mm"]),
        y_mm=_to_float(j["y_mm"]),
        has_physical=j["has_physical"],
    )


def _to_detection(j: Mapping[str, Any], images: ImageReader) -> Detection:
    return Detection(
        j["class_name"],
        _to_region(j["box"], images),
        _to_float(j["confidence"]),
        class_id=j["class_id"],
        mask=images.read(j["mask"]),
        mask_x=j["mask_x"],
        mask_y=j["mask_y"],
        contours=[_to_points(contour) for contour in j["contours"]],
        text=j["text"],
    )


def _to_measurement(j: Mapping[str, Any], _images: ImageReader) -> Measurement:
    lower, upper = _to_float(j["lower"]), _to_float(j["upper"])
    return Measurement(
        j["name"],
        _to_float(j["value"]),
        j["unit"],
        lower=None if lower == -math.inf else lower,
        upper=None if upper == math.inf else upper,
        verdict=j["verdict"],
    )


def _to_anomaly(j: Mapping[str, Any], images: ImageReader) -> AnomalyResult:
    return AnomalyResult(_to_float(j["score"]), images.read(j["heatmap"]))


def _to_line(j: Mapping[str, Any], _images: ImageReader) -> Line2D:
    return Line2D(
        _to_point(j["p1_px"]),
        _to_point(j["p2_px"]),
        score=_to_float(j["score"]),
        rms=_to_float(j["rms"]),
        p1_mm=_to_point(j["p1_mm"]),
        p2_mm=_to_point(j["p2_mm"]),
        has_physical=j["has_physical"],
    )


def _to_circle(j: Mapping[str, Any], _images: ImageReader) -> Circle2D:
    return Circle2D(
        _to_point(j["center_px"]),
        _to_float(j["radius_px"]),
        score=_to_float(j["score"]),
        rms=_to_float(j["rms"]),
        center_mm=_to_point(j["center_mm"]),
        radius_mm=_to_float(j["radius_mm"]),
        has_physical=j["has_physical"],
    )


# 写：从脚本返回的值到 JSON。where 说明是哪个值，写在报错里。


def _wrong(where: str, expected: str, value: Any) -> ScriptError:
    return ScriptError(f"{where} must be {expected}, not {type(value).__name__}")


def _number(value: Any, where: str) -> float | str:
    if isinstance(value, (str, bytes)):
        raise _wrong(where, "a number", value)
    try:
        number = float(value)
    except (TypeError, ValueError, OverflowError):
        raise _wrong(where, "a number", value) from None
    return number if math.isfinite(number) else repr(number)


def _integer(value: Any, where: str, limits: range = _INT64) -> int:
    try:
        number = operator.index(value)
    except TypeError:
        raise _wrong(where, "an integer", value) from None
    if number not in limits:
        raise ScriptError(f"{where} is too large: {number}")
    return int(number)


def _boolean(value: Any, where: str) -> bool:
    if not isinstance(value, (bool, np.bool_)):
        raise _wrong(where, "True or False", value)
    return bool(value)


def _text(value: Any, where: str) -> str:
    if not isinstance(value, str):
        raise _wrong(where, "a string", value)
    return value.encode("utf-8", "replace").decode("utf-8")  # 不成对的代理字符 C++ 那边不收


def _point(value: Any, where: str) -> list[float | str]:
    flat = _points(value, where)
    if len(flat) != 2:
        raise ScriptError(f"{where} must be one point (x, y)")
    return flat


def _points(value: Any, where: str) -> list[float | str]:
    try:
        array = np.asarray(value, np.float64)
    except (TypeError, ValueError):
        raise _wrong(where, "points (N x 2)", value) from None
    # N×2，cv2.findContours 给的 N×1×2，或者就一个点。
    if array.size % 2 or (array.size and array.shape[-1] != 2):
        raise ScriptError(f"{where} must be points (N x 2), its shape is {array.shape}")
    flat = array.reshape(-1)
    if np.isfinite(flat).all():
        return flat.tolist()
    return [v if math.isfinite(v) else repr(v) for v in flat.tolist()]


def _image(value: Any, where: str, images: ImageWriter) -> dict[str, Any]:
    if not isinstance(value, np.ndarray):
        raise _wrong(where, "an image (numpy array)", value)
    shape = value.shape
    if len(shape) == 3 and shape[2] == 1:
        value = value[:, :, 0]
    elif not (len(shape) == 2 or (len(shape) == 3 and shape[2] in (3, 4))):
        raise ScriptError(f"{where} must be height x width or height x width x 3, not {shape}")
    if value.size == 0:
        raise ScriptError(f"{where} is an empty image")
    if value.dtype == np.bool_:
        value = value.view(np.uint8) * np.uint8(255)
    elif value.dtype == np.float64:
        value = value.astype(np.float32)
    elif value.dtype not in _DEPTH_NAMES:
        raise ScriptError(f"{where} must be uint8, uint16 or float32, not {value.dtype}")
    return images.add(value)


def _mask(value: Any, where: str, images: ImageWriter) -> dict[str, Any] | None:
    if value is None:
        return None
    if not isinstance(value, np.ndarray):
        raise _wrong(where, "a mask (numpy array)", value)
    if value.ndim == 3 and value.shape[2] == 1:
        value = value[:, :, 0]
    if value.ndim != 2 or value.dtype not in (np.bool_, np.uint8):
        raise ScriptError(
            f"{where} must be height x width, bool or uint8, not {value.shape} {value.dtype}"
        )
    return _image(value != 0, where, images) if value.size else None


def _instance(value: Any, expected: type, where: str) -> None:
    if not isinstance(value, expected):
        raise _wrong(where, f"an oi.{expected.__name__}", value)


def _region(value: Any, where: str, images: ImageWriter) -> dict[str, Any]:
    _instance(value, Region, where)
    if value.kind not in _KINDS:
        raise ScriptError(f"{where}.kind must be one of {', '.join(_KINDS)}, not {value.kind!r}")
    numbers = {
        key: _number(getattr(value, key), f"{where}.{key}")
        for key in ("cx", "cy", "width", "height", "angle_deg")
    }
    polygon: list[float | str] = []
    mask = None
    if value.kind == "polygon":
        polygon = _points(value.polygon, f"{where}.polygon")
    elif value.kind == "mask":
        mask = _mask(value.mask, f"{where}.mask", images)
    return {"kind": value.kind, **numbers, "polygon": polygon, "mask": mask}


def _pose(value: Any, where: str, _images: ImageWriter) -> dict[str, Any]:
    _instance(value, Pose2D, where)
    numbers = {
        key: _number(getattr(value, key), f"{where}.{key}")
        for key in ("x_px", "y_px", "x_mm", "y_mm", "angle_deg", "scale", "score")
    }
    return {**numbers, "has_physical": _boolean(value.has_physical, f"{where}.has_physical")}


def _detection(value: Any, where: str, images: ImageWriter) -> dict[str, Any]:
    _instance(value, Detection, where)
    return {
        "class_id": _integer(value.class_id, f"{where}.class_id", _INT32),
        "class_name": _text(value.class_name, f"{where}.class_name"),
        "confidence": _number(value.confidence, f"{where}.confidence"),
        "box": _region(value.box, f"{where}.box", images),
        "mask": _mask(value.mask, f"{where}.mask", images),
        "mask_x": _integer(value.mask_x, f"{where}.mask_x", _INT32),
        "mask_y": _integer(value.mask_y, f"{where}.mask_y", _INT32),
        "contours": [_points(c, f"{where}.contours[{i}]") for i, c in enumerate(value.contours)],
        "text": _text(value.text, f"{where}.text"),
    }


def _measurement(value: Any, where: str, _images: ImageWriter) -> dict[str, Any]:
    _instance(value, Measurement, where)
    verdict = value.verdict
    if isinstance(verdict, (bool, np.bool_)):
        verdict = "pass" if verdict else "fail"
    if verdict not in _VERDICTS:
        raise ScriptError(f"{where}.verdict must be True, False or 'unknown', not {verdict!r}")
    return {
        "name": _text(value.name, f"{where}.name"),
        "value": _number(value.value, f"{where}.value"),
        "unit": _text(value.unit, f"{where}.unit"),
        "lower": "-inf" if value.lower is None else _number(value.lower, f"{where}.lower"),
        "upper": "inf" if value.upper is None else _number(value.upper, f"{where}.upper"),
        "verdict": verdict,
    }


def _anomaly(value: Any, where: str, images: ImageWriter) -> dict[str, Any]:
    _instance(value, AnomalyResult, where)
    heatmap = value.heatmap
    if heatmap is not None:
        if not isinstance(heatmap, np.ndarray) or heatmap.ndim != 2:
            raise ScriptError(f"{where}.heatmap must be a height x width numpy array")
        heatmap = _image(heatmap.astype(np.float32, copy=False), f"{where}.heatmap", images)
    return {"score": _number(value.score, f"{where}.score"), "heatmap": heatmap}


def _line(value: Any, where: str, _images: ImageWriter) -> dict[str, Any]:
    _instance(value, Line2D, where)
    return {
        "p1_px": _point(value.p1_px, f"{where}.p1_px"),
        "p2_px": _point(value.p2_px, f"{where}.p2_px"),
        "p1_mm": _point(value.p1_mm, f"{where}.p1_mm"),
        "p2_mm": _point(value.p2_mm, f"{where}.p2_mm"),
        "has_physical": _boolean(value.has_physical, f"{where}.has_physical"),
        "rms": _number(value.rms, f"{where}.rms"),
        "score": _number(value.score, f"{where}.score"),
    }


def _circle(value: Any, where: str, _images: ImageWriter) -> dict[str, Any]:
    _instance(value, Circle2D, where)
    return {
        "center_px": _point(value.center_px, f"{where}.center_px"),
        "radius_px": _number(value.radius_px, f"{where}.radius_px"),
        "center_mm": _point(value.center_mm, f"{where}.center_mm"),
        "radius_mm": _number(value.radius_mm, f"{where}.radius_mm"),
        "has_physical": _boolean(value.has_physical, f"{where}.has_physical"),
        "rms": _number(value.rms, f"{where}.rms"),
        "score": _number(value.score, f"{where}.score"),
    }


_Decode = Callable[[Any, ImageReader], Any]
_Encode = Callable[[Any, str, ImageWriter], Any]


def _list_of(decode: _Decode, encode: _Encode) -> tuple[_Decode, _Encode]:
    def encode_list(value: Any, where: str, images: ImageWriter) -> list[Any]:
        if not isinstance(value, (list, tuple)):
            raise _wrong(where, "a list", value)
        return [encode(item, f"{where}[{i}]", images) for i, item in enumerate(value)]

    return lambda j, images: [decode(item, images) for item in j], encode_list


_CODECS: dict[str, tuple[_Decode, _Encode]] = {
    "bool": (lambda j, _: j, lambda v, where, _: _boolean(v, where)),
    "std::int64_t": (lambda j, _: j, lambda v, where, _: _integer(v, where)),
    "double": (lambda j, _: _to_float(j), lambda v, where, _: _number(v, where)),
    "std::string": (lambda j, _: j, lambda v, where, _: _text(v, where)),
    "Image": (lambda j, images: images.read(j), _image),
    "Region": (_to_region, _region),
    "Pose2D": (_to_pose, _pose),
    "AnomalyResult": (_to_anomaly, _anomaly),
    "std::vector<Pose2D>": _list_of(_to_pose, _pose),
    "std::vector<Detection>": _list_of(_to_detection, _detection),
    "std::vector<Measurement>": _list_of(_to_measurement, _measurement),
    "std::vector<Line2D>": _list_of(_to_line, _line),
    "std::vector<Circle2D>": _list_of(_to_circle, _circle),
}


def decode_value(type_name: str, value: Any, images: ImageReader) -> Any:
    return _CODECS[type_name][0](value, images)


def encode_value(type_name: str, value: Any, where: str, images: ImageWriter) -> Any:
    return _CODECS[type_name][1](value, where, images)


def encode_outputs(cls: type[Operator], result: Any, images: ImageWriter) -> list[Any]:
    """run() 返回的东西，按 cls.outputs 的顺序。"""
    names = [port.name for port in cls.outputs]
    if not isinstance(result, Mapping):
        if len(names) == 1:
            result = {names[0]: result}
        elif result is None and not names:
            result = {}
        else:
            raise ScriptError(
                f"run() must return a dict with {', '.join(names) or 'nothing in it'}, "
                f"not {type(result).__name__}"
            )
    for name in names:
        if name not in result:
            raise ScriptError(f'run() did not return "{name}"')
    for name in result:
        if name not in names:
            raise ScriptError(f'run() returned "{name}", which is not in outputs')
    return [
        encode_value(port.type, result[port.name], f'output "{port.name}"', images)
        for port in cls.outputs
    ]
