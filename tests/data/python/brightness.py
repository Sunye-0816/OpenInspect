# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""oi_cli 的测试用：平均亮度。"""
import openinspect as oi


class Brightness(oi.Operator):
    label = "平均亮度"
    summary = "Mean gray value"
    inputs = [oi.Port("image", oi.Image, "图像")]
    outputs = [oi.Port("measurements", list[oi.Measurement], "亮度")]
    params = [oi.Param("max_mean", 100.0, "上限", min=0, max=65535)]

    def run(self, image):
        return [oi.Measurement("mean", image.mean(), upper=self.max_mean)]
