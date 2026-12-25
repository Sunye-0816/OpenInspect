# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""脚本怎么声明自己：算子的基类、端口和参数。写错了在那一行就报，说清楚错在哪。"""
from __future__ import annotations

import inspect
import keyword
import math
import re
from collections.abc import Iterable, Mapping, Sequence
from typing import Any

import numpy as np

from openinspect.values import (
    AnomalyResult,
    Circle2D,
    Detection,
    Line2D,
    Measurement,
    Pose2D,
    Region,
)

# 图像就是 numpy 数组：高×宽，或者高×宽×通道，uint8、uint16 或 float32，彩色按 B、G、R。
Image = np.ndarray

USER_LICENSE = "LicenseRef-User-Script"
TIMEOUT_PARAM = "timeout_ms"  # 每个 Python 算子都有，由软件加上

# 端口的类型在脚本里怎么写，和流程里的类型名（core/include/oi/operator.h 的 PortDef::type）。
_PORT_TYPES: dict[Any, str] = {
    Image: "Image",
    Region: "Region",
    Pose2D: "Pose2D",
    AnomalyResult: "AnomalyResult",
    list[Pose2D]: "std::vector<Pose2D>",
    list[Detection]: "std::vector<Detection>",
    list[Measurement]: "std::vector<Measurement>",
    list[Line2D]: "std::vector<Line2D>",
    list[Circle2D]: "std::vector<Circle2D>",
    bool: "bool",
    int: "std::int64_t",
    float: "double",
    str: "std::string",
}
_PORT_TYPE_HELP = (
    "oi.Image, oi.Region, oi.Pose2D, oi.AnomalyResult, list[oi.Pose2D], list[oi.Detection], "
    "list[oi.Measurement], list[oi.Line2D], list[oi.Circle2D], bool, int, float or str"
)
_NAME = re.compile(r"[A-Za-z][A-Za-z0-9_]*")
_INT64 = range(-(2**63), 2**63)


class ScriptError(Exception):
    """脚本写得不对。line 是第几行，不写时按出错的地方算。"""

    def __init__(self, message: str, line: int | None = None) -> None:
        super().__init__(message)
        self.line = line


def _check_name(what: str, name: Any) -> None:
    if not isinstance(name, str) or not _NAME.fullmatch(name) or keyword.iskeyword(name):
        raise ScriptError(
            f"{what} name {name!r} must be letters, digits and underscores, starting with a letter"
        )


def _check_text(what: str, value: Any) -> None:
    if not isinstance(value, str):
        raise ScriptError(f"{what} must be a string, not {type(value).__name__}")
    try:
        value.encode("utf-8")
    except UnicodeEncodeError:
        raise ScriptError(f"{what} is not valid Unicode text") from None


class Port:
    """一个输入或者输出。

    name：输入的名字就是 run() 的参数名，输出的名字是 run() 返回的字典里的键。
    type：见 _PORT_TYPE_HELP。label：界面上显示的名字。
    """

    def __init__(self, name: str, type: Any, label: str = "") -> None:
        _check_name("port", name)
        _check_text(f'label of port "{name}"', label)
        try:
            type_name = _PORT_TYPES.get(type)
        except TypeError:  # 不能当键的东西
            type_name = None
        if type_name is None:
            raise ScriptError(f'port "{name}" has type {type!r}; use {_PORT_TYPE_HELP}')
        self.name = name
        self.type = type_name
        self.label = label


class Param:
    """一个参数，脚本里用 self.<名字> 取值。类型按默认值定：bool、int、float 或 str。

    min、max：数的范围，要写就两个都写。
    choices：字符串只能取其中一个，写成 ["a", "b"] 或者 [("a", "界面上的名字"), ...]。
    advanced：参数面板里默认收起。needs_stop：运行中不能改，加载模型用的参数要写上。
    名字以 _path 结尾的字符串是文件路径，相对路径从流程文件所在的目录算。
    """

    def __init__(
        self,
        name: str,
        default: bool | int | float | str,
        label: str = "",
        *,
        description: str = "",
        unit: str = "",
        min: float | None = None,
        max: float | None = None,
        choices: Iterable[str | tuple[str, str]] | None = None,
        advanced: bool = False,
        needs_stop: bool = False,
    ) -> None:
        _check_name("parameter", name)
        what = f'parameter "{name}"'
        if name == TIMEOUT_PARAM:
            raise ScriptError(f"{what} is added by OpenInspect, use another name")
        for key, text in (("label", label), ("description", description), ("unit", unit)):
            _check_text(f"{key} of {what}", text)
        if type(default) not in (bool, int, float, str):
            raise ScriptError(
                f"{what}: the default value must be a bool, int, float or str, "
                f"not {type(default).__name__}"
            )
        if isinstance(default, str):
            _check_text(f"default value of {what}", default)
        self.name = name
        self.label = label
        self.description = description
        self.unit = unit
        self.type = type(default)
        self.min = min
        self.max = max
        self.choices = _parse_choices(what, choices)
        self.advanced = bool(advanced)
        self.needs_stop = bool(needs_stop)
        if (min is None) != (max is None):
            raise ScriptError(f"{what}: write both min and max, or neither")
        if min is not None and max is not None:
            if self.type not in (int, float):
                raise ScriptError(f"{what}: min and max are only for numbers")
            if not (math.isfinite(min) and math.isfinite(max) and min < max):
                raise ScriptError(f"{what}: min must be less than max")
        if self.choices and self.type is not str:
            raise ScriptError(f"{what}: choices are only for strings")
        self.default = self.check(default)

    def check(self, value: Any) -> bool | int | float | str:
        """看一个值能不能用，返回这个参数的类型的值。"""
        what = f'parameter "{self.name}"'
        if self.type is float and type(value) is int:
            value = float(value)
        if type(value) is not self.type:
            raise ScriptError(
                f"{what} is a {self.type.__name__}, got {type(value).__name__} {value!r}"
            )
        if self.type is float and not math.isfinite(value):
            raise ScriptError(f"{what} must be a finite number")
        if self.type is int and value not in _INT64:
            raise ScriptError(f"{what} does not fit in 64 bits")
        if self.min is not None and self.max is not None and not self.min <= value <= self.max:
            raise ScriptError(f"{what}: {value!r} is not between {self.min} and {self.max}")
        if self.choices and value not in [v for v, _ in self.choices]:
            raise ScriptError(f"{what}: {value!r} is not one of the choices")
        return value


def _parse_choices(what: str, choices: Any) -> list[tuple[str, str]]:
    if choices is None:
        return []
    if isinstance(choices, str):
        raise ScriptError(f"{what}: choices must be a list")
    parsed: list[tuple[str, str]] = []
    for choice in choices:
        pair = (choice, "") if isinstance(choice, str) else choice
        if not (
            isinstance(pair, (tuple, list))
            and len(pair) == 2
            and all(isinstance(text, str) for text in pair)
        ):
            raise ScriptError(f"{what}: choices must be strings or (value, label) pairs")
        for text in pair:
            _check_text(f"choice of {what}", text)
        if pair[0] in [v for v, _ in parsed]:
            raise ScriptError(f"{what}: choice {pair[0]!r} is there twice")
        parsed.append((pair[0], pair[1]))
    if not parsed:
        raise ScriptError(f"{what}: choices is empty")
    return parsed


class Operator:
    """算子的基类。一个脚本写一个它的子类，至少要写 run()。"""

    label: str = ""  # 界面上显示的名字
    summary: str = ""  # 一句话说明做什么
    version: str = "1.0.0"
    license: str = USER_LICENSE
    side_effects: bool = False  # 会写 PLC、发网络消息、写文件：试跑时不运行它
    inputs: Sequence[Port] = ()
    outputs: Sequence[Port] = ()
    params: Sequence[Param] = ()

    def __init_subclass__(cls, **kwargs: Any) -> None:
        super().__init_subclass__(**kwargs)
        _check_class(cls)

    def init(self) -> None:
        """开始运行前做一次：加载模型、模板。最多 60 秒。"""

    def run(self, **inputs: Any) -> Any:
        """每张图一次。参数是输入端口，返回 {输出端口: 值}；只有一个输出时可以直接返回它的值。"""
        raise NotImplementedError


def _check_class(cls: type[Operator]) -> None:
    for key in ("label", "summary", "version", "license"):
        _check_text(key, getattr(cls, key))
    if not isinstance(cls.side_effects, bool):
        raise ScriptError("side_effects must be True or False")
    for key, kind in (("inputs", Port), ("outputs", Port), ("params", Param)):
        items = getattr(cls, key)
        if not isinstance(items, (list, tuple)) or not all(isinstance(i, kind) for i in items):
            raise ScriptError(f"{key} must be a list of oi.{kind.__name__}")
        names = [item.name for item in items]
        for name in names:
            if names.count(name) > 1:
                raise ScriptError(f'"{name}" is in {key} twice')
    for param in cls.params:
        if hasattr(cls, param.name):
            raise ScriptError(
                f'parameter "{param.name}" has the same name as {cls.__name__}.{param.name}, '
                "use another name"
            )
    if cls.run is not Operator.run:
        names = [port.name for port in cls.inputs]
        try:
            inspect.signature(cls.run).bind(None, **dict.fromkeys(names))
        except TypeError:
            code = getattr(cls.run, "__code__", None)
            raise ScriptError(
                f"run() must take the inputs: def run({', '.join(['self', *names])})",
                getattr(code, "co_firstlineno", None),
            ) from None


def describe(cls: type[Operator]) -> dict[str, Any]:
    """算子的声明，字段同 docs/api/service-api.md 3.2 的注册表。"""

    def ports(items: Sequence[Port]) -> list[dict[str, str]]:
        return [{"name": p.name, "type": p.type, "label": p.label} for p in items]

    params = []
    for p in cls.params:
        param: dict[str, Any] = {
            "name": p.name,
            "label": p.label,
            "description": p.description,
            "type": _PORT_TYPES[p.type],
            "default": p.default,
            "unit": p.unit,
            "choices": [{"value": value, "label": label} for value, label in p.choices],
            "advanced": p.advanced,
            "needs_stop": p.needs_stop,
        }
        if p.min is not None and p.max is not None:
            param["min"], param["max"] = float(p.min), float(p.max)
        params.append(param)
    return {
        "label": cls.label,
        "summary": cls.summary,
        "version": cls.version,
        "license": cls.license,
        "side_effects": cls.side_effects,
        "inputs": ports(cls.inputs),
        "outputs": ports(cls.outputs),
        "params": params,
    }


def create(cls: type[Operator], values: Mapping[str, Any]) -> Operator:
    """造一个实例，填好参数，没给的用默认值。不调 init()。"""
    params = {param.name: param for param in cls.params}
    for name in values:
        if name not in params:
            raise ScriptError(f'there is no parameter "{name}"')
    operator = cls.__new__(cls)
    for name, param in params.items():
        setattr(operator, name, param.check(values.get(name, param.default)))
    operator.__init__()  # type: ignore[misc]
    return operator
