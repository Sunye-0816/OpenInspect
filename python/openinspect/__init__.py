# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""用 Python 写 OpenInspect 的检测算子（任务 045）。

一个 .py 文件写一个算子，文件名就是算子名：

    import openinspect as oi

    class Brightness(oi.Operator):
        label = "平均亮度"
        inputs = [oi.Port("image", oi.Image, "图像")]
        outputs = [oi.Port("mean", float, "平均值")]

        def run(self, image):
            return image.mean()

只用标准库和 numpy。在自己的电脑上试：oi.run_file(Brightness, "a.png")。
"""
from openinspect.declare import Image, Operator, Param, Port, ScriptError
from openinspect.local import run_file
from openinspect.values import (
    AnomalyResult,
    Circle2D,
    Detection,
    Line2D,
    Measurement,
    Pose2D,
    Region,
)

__all__ = [
    "AnomalyResult",
    "Circle2D",
    "Detection",
    "Image",
    "Line2D",
    "Measurement",
    "Operator",
    "Param",
    "Port",
    "Pose2D",
    "Region",
    "ScriptError",
    "run_file",
]
