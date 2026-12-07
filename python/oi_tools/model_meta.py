# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""model.json：随每个导出的 ONNX 模型一起发布的元数据文件。

C++ 推理插件读取它来获得输入尺寸、归一化参数和类别名。
它的格式是 C++ 和 Python 共用的契约（见 AGENTS.md 第 3 节）。
"""
from __future__ import annotations

import json
from dataclasses import asdict, dataclass, field
from pathlib import Path

SCHEMA_VERSION = 1
TASKS = ("detect", "segment", "anomaly", "classify")


@dataclass
class ModelMeta:
    name: str
    task: str                       # TASKS 中的一项
    architecture: str               # 例如 "rf-detr-l"、"dinomaly2-l"
    license: str                    # 权重的 SPDX 许可证，例如 "Apache-2.0"
    input_width: int
    input_height: int
    input_channels: int = 3
    mean: list[float] = field(default_factory=lambda: [0.485, 0.456, 0.406])
    std: list[float] = field(default_factory=lambda: [0.229, 0.224, 0.225])
    classes: list[str] = field(default_factory=list)
    onnx_opset: int = 17
    schema_version: int = SCHEMA_VERSION

    def validate(self) -> None:
        if self.task not in TASKS:
            raise ValueError(f"task must be one of {TASKS}, got {self.task!r}")
        if self.input_width <= 0 or self.input_height <= 0:
            raise ValueError("input size must be positive")
        if self.onnx_opset < 17:
            raise ValueError("ONNX opset must be >= 17")
        if len(self.mean) != self.input_channels or len(self.std) != self.input_channels:
            raise ValueError("mean/std length must equal input_channels")
        if self.task in ("detect", "segment", "classify") and not self.classes:
            raise ValueError(f"task {self.task!r} needs a class list")
        if not self.license:
            raise ValueError("license is required")

    def save(self, path: str | Path) -> None:
        self.validate()
        Path(path).write_text(json.dumps(asdict(self), indent=2, ensure_ascii=False) + "\n",
                              encoding="utf-8")

    @classmethod
    def load(cls, path: str | Path) -> ModelMeta:
        meta = cls(**json.loads(Path(path).read_text(encoding="utf-8")))
        meta.validate()
        return meta
