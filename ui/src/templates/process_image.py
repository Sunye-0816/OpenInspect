# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
# 把光照不均匀的图弄平，交给后面的算子接着用。
import cv2
import numpy as np
import openinspect as oi


class FlattenLight(oi.Operator):
    label = "弄平光照"
    summary = "Removes uneven lighting"
    inputs = [oi.Port("image", oi.Image, "图像")]
    outputs = [oi.Port("image", oi.Image, "弄平以后的图")]
    params = [
        oi.Param("blur", 101, "多大范围算背景", unit="px", min=3, max=1001),
        oi.Param("level", 128, "弄平以后的亮度", min=0, max=255),
    ]

    def run(self, image):
        gray = image if image.ndim == 2 else cv2.cvtColor(image, cv2.COLOR_BGR2GRAY)
        background = cv2.blur(gray, (self.blur, self.blur))
        flat = gray.astype(np.float32) - background + self.level
        # 只有一个输出时可以直接返回它；和输入一样大的图自动带上原来的标定，后面照样能量毫米。
        return np.clip(flat, 0, 255).astype(np.uint8)
