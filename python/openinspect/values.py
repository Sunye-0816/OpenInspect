# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""算子之间传的结果，和 core/include/oi/types.h 里的同名类型一样，字段名也一样。

像素坐标的原点在左上角像素的中心，x 向右，y 向下，和 OpenCV 相同。角度在图像上看逆时针为正，和
cv2.getRotationMatrix2D 相同、和 cv2.minAreaRect 相反。带 _mm 的物理坐标只在 has_physical 为 True 时
才有效。
"""
from __future__ import annotations

import math
from collections.abc import Sequence
from dataclasses import dataclass, field
from typing import Any

import numpy as np

# 一个点。返回时写元组、列表都行。
Point = tuple[float, float]

_EPSILON = 1e-6  # 取整时容下的舍入误差


@dataclass
class Region:
    """图上的一块：正矩形、旋转矩形、多边形或者掩膜。用下面几个 from_ 开头的方法来建。"""

    kind: str = "rect"  # "rect"、"rotated_rect"、"polygon"、"mask"
    cx: float = 0.0  # 矩形的中心和宽高
    cy: float = 0.0
    width: float = 0.0
    height: float = 0.0
    angle_deg: float = 0.0
    polygon: Any = None  # 多边形的顶点，N×2
    mask: np.ndarray | None = None  # 和图一样大，0 是外面

    @classmethod
    def from_xywh(cls, x: float, y: float, w: float, h: float) -> Region:
        """左上角的像素和宽高，和 cv2.boundingRect 给的一样：from_xywh(*cv2.boundingRect(c))。"""
        return cls("rect", x + w / 2 - 0.5, y + h / 2 - 0.5, w, h)

    @classmethod
    def from_rotated_rect(cls, rect: Sequence[Any]) -> Region:
        """cv2.minAreaRect 给的 ((中心 x, y), (宽, 高), 角度)。"""
        (cx, cy), (w, h), angle = rect
        return cls("rotated_rect", cx, cy, w, h, -angle)

    @classmethod
    def from_polygon(cls, points: Any) -> Region:
        """顶点，N×2；cv2.findContours 给的轮廓也行。"""
        return cls("polygon", polygon=points)

    @classmethod
    def from_mask(cls, mask: np.ndarray) -> Region:
        """和图一样大的掩膜，不是 0 的地方算里面。"""
        return cls("mask", mask=mask)

    def to_xywh(self) -> tuple[int, int, int, int]:
        """正好包住它的正矩形：左上角的像素和宽高，from_xywh 反过来。可能有一部分在图外面。"""
        if self.kind == "mask":
            if self.mask is None or not self.mask.any():
                return 0, 0, 0, 0
            rows = np.flatnonzero(self.mask.any(axis=1))
            cols = np.flatnonzero(self.mask.any(axis=0))
            x0, y0 = int(cols[0]), int(rows[0])
            return x0, y0, int(cols[-1]) + 1 - x0, int(rows[-1]) + 1 - y0
        if self.kind == "polygon":
            points = np.asarray(self.polygon, np.float64).reshape(-1, 2)
            if len(points) == 0:
                return 0, 0, 0, 0
            # 顶点是像素的中心，它所在的像素要包进去。
            x0, y0 = (int(math.floor(v + 0.5)) for v in points.min(axis=0))
            x1, y1 = (int(math.floor(v + 0.5)) + 1 for v in points.max(axis=0))
            return x0, y0, x1 - x0, y1 - y0
        a = math.radians(self.angle_deg) if self.kind == "rotated_rect" else 0.0
        half_w = (abs(self.width * math.cos(a)) + abs(self.height * math.sin(a))) / 2
        half_h = (abs(self.width * math.sin(a)) + abs(self.height * math.cos(a))) / 2
        x0 = math.floor(self.cx - half_w + 0.5 + _EPSILON)
        y0 = math.floor(self.cy - half_h + 0.5 + _EPSILON)
        x1 = math.ceil(self.cx + half_w + 0.5 - _EPSILON)
        y1 = math.ceil(self.cy + half_h + 0.5 - _EPSILON)
        return x0, y0, x1 - x0, y1 - y0

    def crop(self, image: np.ndarray) -> np.ndarray:
        """图上包住它的那一块，超出图的部分去掉。不拷贝，要改先 copy()。"""
        x, y, w, h = self.to_xywh()
        return image[max(y, 0) : max(y + h, 0), max(x, 0) : max(x + w, 0)]


@dataclass
class Pose2D:
    """一个位置和方向。"""

    x_px: float = 0.0
    y_px: float = 0.0
    angle_deg: float = 0.0
    scale: float = field(default=1.0, kw_only=True)
    score: float = field(default=0.0, kw_only=True)
    x_mm: float = field(default=0.0, kw_only=True)
    y_mm: float = field(default=0.0, kw_only=True)
    has_physical: bool = field(default=False, kw_only=True)


@dataclass
class Detection:
    """找到的一个目标：缺陷、零件、条码、一行字。"""

    class_name: str = ""
    box: Region = field(default_factory=Region)
    confidence: float = 1.0
    class_id: int = field(default=-1, kw_only=True)
    # 目标的掩膜，不是 0 的地方算目标。只截取目标那一块，左上角在原图的 (mask_x, mask_y)。
    mask: np.ndarray | None = field(default=None, kw_only=True)
    mask_x: int = field(default=0, kw_only=True)
    mask_y: int = field(default=0, kw_only=True)
    # 轮廓，每条 N×2，原图的像素坐标；cv2.findContours 给的也行。外轮廓和孔都在里面。
    contours: Sequence[Any] = field(default=(), kw_only=True)
    text: str = field(default="", kw_only=True)  # 读出来的内容


@dataclass
class Measurement:
    """一个测量值。写了上下限，建的时候就判好合格不合格；也可以自己写 verdict。"""

    name: str
    value: float
    unit: str = ""  # "px"、"mm"、"deg" 等
    lower: float | None = field(default=None, kw_only=True)  # None 是不限
    upper: float | None = field(default=None, kw_only=True)
    # "pass"、"fail"、"unknown"（只报数，不影响总判定），也可以写 True、False。
    verdict: str | bool | None = field(default=None, kw_only=True)

    def __post_init__(self) -> None:
        if isinstance(self.verdict, (bool, np.bool_)):
            self.verdict = "pass" if self.verdict else "fail"
        elif self.verdict is None:
            if self.lower is None and self.upper is None:
                self.verdict = "unknown"
            else:
                above = self.lower is None or self.value >= self.lower
                below = self.upper is None or self.value <= self.upper
                self.verdict = "pass" if above and below else "fail"


@dataclass
class AnomalyResult:
    """缺陷检测的结果：整张图的分数，和每个地方的分数（可以没有）。"""

    score: float
    heatmap: np.ndarray | None = None


@dataclass
class Line2D:
    """一条直线，用上面的两个端点表示。"""

    p1_px: Point
    p2_px: Point
    score: float = field(default=0.0, kw_only=True)
    rms: float = field(default=0.0, kw_only=True)
    p1_mm: Point = field(default=(0.0, 0.0), kw_only=True)
    p2_mm: Point = field(default=(0.0, 0.0), kw_only=True)
    has_physical: bool = field(default=False, kw_only=True)


@dataclass
class Circle2D:
    """一个圆。"""

    center_px: Point
    radius_px: float
    score: float = field(default=0.0, kw_only=True)
    rms: float = field(default=0.0, kw_only=True)
    center_mm: Point = field(default=(0.0, 0.0), kw_only=True)
    radius_mm: float = field(default=0.0, kw_only=True)
    has_physical: bool = field(default=False, kw_only=True)
