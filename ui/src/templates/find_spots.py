# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
# 找比周围暗的小点，数一数，太多就不合格。
import cv2
import numpy as np
import openinspect as oi


class FindSpots(oi.Operator):
    label = "找黑点"
    summary = "Finds dark spots and counts them"
    inputs = [oi.Port("image", oi.Image, "图像")]
    outputs = [
        oi.Port("detections", list[oi.Detection], "黑点"),
        oi.Port("measurements", list[oi.Measurement], "个数"),
    ]
    params = [
        oi.Param("threshold", 80, "比这个暗才算", min=0, max=255),
        oi.Param("min_area", 20.0, "最小面积", unit="px²", min=0, max=1e6),
        oi.Param("max_count", 0, "最多允许几个", min=0, max=1000),
    ]

    def init(self):  # 开始运行前做一次：加载模型、模板放在这里，用不着可以删掉
        self.kernel = np.ones((3, 3), np.uint8)

    def run(self, image):  # 每张图做一次，image 是 numpy 数组，只能读；要改先 image.copy()
        gray = image if image.ndim == 2 else cv2.cvtColor(image, cv2.COLOR_BGR2GRAY)
        dark = cv2.inRange(gray, 0, self.threshold)
        dark = cv2.morphologyEx(dark, cv2.MORPH_OPEN, self.kernel)  # 去掉零星的噪点
        contours, _ = cv2.findContours(dark, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
        spots = []
        for contour in contours:
            if cv2.contourArea(contour) >= self.min_area:
                box = oi.Region.from_xywh(*cv2.boundingRect(contour))
                spots.append(oi.Detection("黑点", box, contours=[contour]))
        return {
            "detections": spots,
            "measurements": [oi.Measurement("黑点个数", len(spots), "个", upper=self.max_count)],
        }
