# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
# 找图里最大的亮（或者暗）的零件，量它的长和宽。
import cv2
import openinspect as oi


class MeasureSize(oi.Operator):
    label = "量长宽"
    summary = "Measures the length and width of the largest part"
    inputs = [oi.Port("image", oi.Image, "图像")]
    outputs = [
        oi.Port("measurements", list[oi.Measurement], "长和宽"),
        oi.Port("part", oi.Region, "零件"),
    ]
    params = [
        oi.Param("part_is", "bright", "零件比背景", choices=[("bright", "亮"), ("dark", "暗")]),
        oi.Param("mm_per_px", 0.0, "一个像素多少毫米", unit="mm", min=0, max=100),
        oi.Param("min_length", 0.0, "长度下限", min=0, max=1e6),
        oi.Param("max_length", 1e6, "长度上限", min=0, max=1e6),
        oi.Param("min_width", 0.0, "宽度下限", min=0, max=1e6),
        oi.Param("max_width", 1e6, "宽度上限", min=0, max=1e6),
    ]

    def run(self, image):
        gray = image if image.ndim == 2 else cv2.cvtColor(image, cv2.COLOR_BGR2GRAY)
        kind = cv2.THRESH_BINARY if self.part_is == "bright" else cv2.THRESH_BINARY_INV
        _, part = cv2.threshold(gray, 0, 255, kind | cv2.THRESH_OTSU)  # 自动定亮暗的分界
        contours, _ = cv2.findContours(part, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
        if not contours:
            raise ValueError("图里没有零件")  # 报错的这一件算出错，原因显示在界面上
        rect = cv2.minAreaRect(max(contours, key=cv2.contourArea))
        width, length = sorted(rect[1])
        unit = "px"
        if self.mm_per_px > 0:  # 填了就换成毫米，上下限也按毫米算
            width, length, unit = width * self.mm_per_px, length * self.mm_per_px, "mm"
        return {
            "measurements": [
                oi.Measurement("长", length, unit, lower=self.min_length, upper=self.max_length),
                oi.Measurement("宽", width, unit, lower=self.min_width, upper=self.max_width),
            ],
            "part": oi.Region.from_rotated_rect(rect),
        }
