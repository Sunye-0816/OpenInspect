# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""model.json：随每个导出的 ONNX 模型一起发布的元数据文件。

C++ 推理插件用核心的 oi/model_meta.h 读取它，拿到输入尺寸、预处理方式和类别名。
它的格式是 C++ 和 Python 共用的契约（见 AGENTS.md 第 3 节），两边的检查规则要保持一致；
各字段的含义见 docs/ARCHITECTURE.md 的“模型元数据 model.json”一节。
"""
from __future__ import annotations

import json
import math
from dataclasses import asdict, dataclass, field, fields
from pathlib import Path
from typing import Any

SCHEMA_VERSION = 2
TASKS = ("detect", "segment", "anomaly", "classify", "text_detect", "text_recognize")
COLORS = ("rgb", "bgr", "gray")
# 每种任务只有一种缩放方式，没列出来的任务是 "stretch"。
_RESIZE_OF = {"text_detect": "keep_ratio", "text_recognize": "fit_height"}
# 直接用发布方给的 ONNX 的任务，opset 可以低一些。
_MIN_OPSET = {"text_detect": 11, "text_recognize": 11}
_MAX_INPUT_SIZE = 16384
_MAX_COUNT = 1_000_000


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


@dataclass
class ModelMeta:
    name: str
    task: str                       # TASKS 中的一项
    architecture: str               # 例如 "rf-detr-medium"
    license: str                    # 权重的 SPDX 许可证表达式，例如 "Apache-2.0"
    input_width: int
    input_height: int
    input_channels: int = 3
    source: str = ""                # 权重来源（下载地址、预训练和训练数据），可为空
    color: str = "rgb"              # COLORS 中的一项；"gray" 对应 1 通道
    resize: str = "stretch"         # 缩放方式，由 task 决定，见 oi/model_meta.h
    mean: list[float] = field(default_factory=lambda: [0.485, 0.456, 0.406])
    std: list[float] = field(default_factory=lambda: [0.229, 0.224, 0.225])
    # 按模型输出的类别槽位排列，下标就是槽位号；空字符串表示这个槽位不用，落在上面的结果不报告。
    classes: list[str] = field(default_factory=list)
    max_detections: int = 0         # 检测、分割：按得分最多取多少个结果再按阈值过滤，0 表示不限制
    onnx_opset: int = 17
    schema_version: int = SCHEMA_VERSION
    # 为 True 时只能用来开发测试，不能交付（例如官方预训练权重转出的模型）。为 False 时不写进文件，
    # 这样加这个字段以前的版本也能读。
    evaluation_only: bool = False

    def validate(self) -> None:
        """检查内容，规则与 C++ 的 oi::parseModelMeta 相同。不合格时抛 ValueError。"""
        if not _is_int(self.schema_version) or self.schema_version != SCHEMA_VERSION:
            raise ValueError(
                f"unsupported schema_version {self.schema_version!r} (expected {SCHEMA_VERSION})")
        for name in ("name", "task", "architecture", "license", "source", "color", "resize"):
            if not isinstance(getattr(self, name), str):
                raise ValueError(f"{name} must be a string")
        if self.task not in TASKS:
            raise ValueError(f"task must be one of {TASKS}, got {self.task!r}")
        if not self.name:
            raise ValueError("name must not be empty")
        if not self.architecture:
            raise ValueError("architecture must not be empty")
        if not self.license:
            raise ValueError("license is required")
        for name in ("input_width", "input_height"):
            value = getattr(self, name)
            if not _is_int(value) or not 1 <= value <= _MAX_INPUT_SIZE:
                raise ValueError(f"{name} must be an integer in [1, {_MAX_INPUT_SIZE}]")
        if not _is_int(self.input_channels) or not 1 <= self.input_channels <= 4:
            raise ValueError("input_channels must be an integer in [1, 4]")
        if self.color not in COLORS:
            raise ValueError(f"color must be one of {COLORS}, got {self.color!r}")
        expected_channels = 1 if self.color == "gray" else 3
        if self.input_channels != expected_channels:
            raise ValueError(f"color {self.color!r} needs input_channels = {expected_channels}, "
                             f"got {self.input_channels}")
        resize = _RESIZE_OF.get(self.task, "stretch")
        if self.resize != resize:
            raise ValueError(f"task {self.task!r} needs resize {resize!r}, got {self.resize!r}")
        for name in ("mean", "std"):
            values = getattr(self, name)
            if not isinstance(values, list) or not all(
                    isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v)
                    for v in values):
                raise ValueError(f"{name} must be a list of finite numbers")
        if len(self.mean) != self.input_channels or len(self.std) != self.input_channels:
            raise ValueError("mean/std length must equal input_channels")
        if not all(v > 0 for v in self.std):
            raise ValueError("std values must be positive")
        if not isinstance(self.classes, list) or not all(isinstance(c, str) for c in self.classes):
            raise ValueError("classes must be a list of strings")
        if not _is_int(self.max_detections) or not 0 <= self.max_detections <= _MAX_COUNT:
            raise ValueError(f"max_detections must be an integer in [0, {_MAX_COUNT}]")
        min_opset = _MIN_OPSET.get(self.task, 17)
        if not _is_int(self.onnx_opset) or self.onnx_opset < min_opset:
            raise ValueError(f"ONNX opset must be >= {min_opset}")
        if not isinstance(self.evaluation_only, bool):
            raise ValueError("evaluation_only must be true or false")
        if self.task != "anomaly" and not any(self.classes):
            raise ValueError(f"task {self.task!r} needs at least one non-empty class name")
        if self.task == "text_recognize" and self.classes[0]:
            raise ValueError("the first class of task 'text_recognize' must be empty "
                             "(the CTC blank)")

    def save(self, path: str | Path) -> None:
        self.validate()
        data = asdict(self)
        if not self.evaluation_only:
            del data["evaluation_only"]
        Path(path).write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n",
                              encoding="utf-8")

    @classmethod
    def from_dict(cls, data: Any) -> ModelMeta:
        """从 JSON 对象构造并检查。未知的键、缺少必填的键或格式版本不对都抛 ValueError。"""
        if not isinstance(data, dict):
            raise ValueError("model.json must be a JSON object")
        known = {f.name for f in fields(cls)}
        unknown = sorted(set(data) - known)
        if unknown:
            raise ValueError(f"unknown key(s) in model.json: {', '.join(unknown)}")
        # 先看格式版本：版本不对时其它字段的含义可能不同。
        if "schema_version" not in data:
            raise ValueError("model.json needs 'schema_version'")
        if data["schema_version"] != SCHEMA_VERSION or not _is_int(data["schema_version"]):
            raise ValueError(f"unsupported schema_version {data['schema_version']!r} "
                             f"(expected {SCHEMA_VERSION})")
        missing = [name for name in ("name", "task", "architecture", "license", "input_width",
                                     "input_height") if name not in data]
        if missing:
            raise ValueError(f"model.json needs {', '.join(repr(m) for m in missing)}")
        meta = cls(**data)
        meta.validate()
        return meta

    @classmethod
    def load(cls, path: str | Path) -> ModelMeta:
        return cls.from_dict(json.loads(Path(path).read_text(encoding="utf-8-sig")))
