# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""把分割模型的掩膜变成轮廓（COCO 的多边形）。只用标准库。

掩膜很粗（SAM 是 256 或 288 格），但每一格是连续的分数，大于 0 的在目标里。沿着分数正好为 0 的地方走
（marching squares），得到的边界比一格细得多，不会是锯齿。
"""
from __future__ import annotations

import math
from collections.abc import Iterable, Sequence

Point = tuple[float, float]
# 四格围成的小方块：左上角那格的列、行，和左上、右上、右下、左下四格的分数。
Cell = tuple[int, int, float, float, float, float]
# 边界和小方块一条边的交点，用边的编号认，免得比小数：左或上端的列、行，是不是竖的。
_Edge = tuple[int, int, bool]

# 比最大一块的这么多还小的，是零星的误判，去掉。
_KEEP_FRACTION = 0.05
_MIN_AREA = 1.0  # 格
# 轮廓可以离原来的边界多远：不到半个像素，也不到四分之一格，再细就是在描误差。
_TOLERANCE_PX = 0.5
_TOLERANCE_CELLS = 0.25


def crossing_cells(grid: Sequence[Sequence[float]]) -> list[Cell]:
    """边界经过的小方块。图外不算目标：那边的分数取图边那格的相反数，边界就正好落在图边上。"""
    height, width = len(grid), len(grid[0])

    def value(x: int, y: int) -> float:
        nearest = grid[min(max(y, 0), height - 1)][min(max(x, 0), width - 1)]
        return nearest if 0 <= x < width and 0 <= y < height else -abs(nearest)

    cells = []
    for y in range(-1, height):
        for x in range(-1, width):
            corners = (value(x, y), value(x + 1, y), value(x + 1, y + 1), value(x, y + 1))
            if 0 < sum(v > 0 for v in corners) < 4:
                cells.append((x, y, *corners))
    return cells


def _segments(cell: Cell) -> list[tuple[_Edge, Point, _Edge]]:
    """小方块里的一两段边界：从哪条边、哪一点，到哪条边。走的时候目标在右手边，外圈是顺时针。"""
    x, y, *corners = cell
    inside = [v > 0 for v in corners]

    def crossing(i: int) -> float:
        """从第 i 个角走到下一个角，走到几分之几时分数是 0。"""
        a, b = corners[i], corners[(i + 1) % 4]
        return a / (a - b)

    def edge(i: int) -> _Edge:
        return ((x, y, False), (x + 1, y, True), (x, y + 1, False), (x, y, True))[i]

    def point(i: int) -> Point:
        # 格子的中心是 0.5，所以小方块从 (x + 0.5, y + 0.5) 开始。
        left, top, t = x + 0.5, y + 0.5, crossing(i)
        return ((left + t, top), (left + 1, top + t), (left + 1 - t, top + 1), (left, top + 1 - t))[
            i
        ]

    # 绕着四个角顺时针走，从目标里走出去的边是起点，走进目标的边是终点。
    leaving = [i for i in range(4) if inside[i] and not inside[(i + 1) % 4]]
    if len(leaving) == 2:
        # 对角的两格是目标：中间平均下来也是目标就连成一块，不是就分成两块。
        step = 1 if sum(corners) > 0 else -1
        return [(edge(i), point(i), edge((i + step) % 4)) for i in leaving]
    (start,) = leaving
    (end,) = (i for i in range(4) if not inside[i] and inside[(i + 1) % 4])
    return [(edge(start), point(start), edge(end))]


def _loops(cells: Iterable[Cell]) -> list[list[Point]]:
    """把一段段边界接成圈。"""
    following = {}
    for cell in cells:
        for start, point, end in _segments(cell):
            following[start] = (point, end)
    loops = []
    while following:
        first = next(iter(following))
        point, edge = following.pop(first)
        loop = [point]
        while edge != first:
            point, edge = following.pop(edge)
            loop.append(point)
        loops.append(loop)
    return loops


def _area(points: Sequence[Point]) -> float:
    """顺时针为正（y 朝下），目标里面的洞是负的。"""
    return 0.5 * sum(
        x0 * y1 - x1 * y0
        for (x0, y0), (x1, y1) in zip(points, [*points[1:], points[0]], strict=True)
    )


def _distance(p: Point, a: Point, b: Point) -> float:
    """点到线段的距离。"""
    dx, dy = b[0] - a[0], b[1] - a[1]
    length = dx * dx + dy * dy
    t = 0.0 if length == 0 else ((p[0] - a[0]) * dx + (p[1] - a[1]) * dy) / length
    t = min(max(t, 0.0), 1.0)
    return math.hypot(p[0] - a[0] - t * dx, p[1] - a[1] - t * dy)


def simplify(points: Sequence[Point], tolerance: float) -> list[Point]:
    """去掉多余的点，剩下的连起来离原来的边界不超过 tolerance（Douglas-Peucker，首尾相接）。"""
    far = max(range(len(points)), key=lambda i: math.dist(points[0], points[i]))
    closed = [*points, points[0]]
    keep = {0, far}
    spans = [(0, far), (far, len(points))]
    while spans:
        begin, end = spans.pop()
        if end - begin < 2:
            continue
        middle = max(
            range(begin + 1, end), key=lambda i: _distance(closed[i], closed[begin], closed[end])
        )
        if _distance(closed[middle], closed[begin], closed[end]) > tolerance:
            keep.add(middle)
            spans += [(begin, middle), (middle, end)]
    return [points[i] for i in sorted(keep)]


def polygons(
    cells: Iterable[Cell], origin: Point, cell_size: tuple[float, float]
) -> list[list[float]]:
    """轮廓，从大到小，点按 [x1, y1, x2, y2, …] 排，单位是原图的像素。

    origin 是掩膜左上角在原图的哪里，cell_size 是一格有多宽、多高。COCO 的多边形写不了洞，所以洞算在
    目标里。
    """
    loops = sorted(((_area(p), p) for p in _loops(cells)), key=lambda loop: -loop[0])
    tolerance = max(_TOLERANCE_PX, _TOLERANCE_CELLS * min(cell_size))
    result = []
    for area, loop in loops:
        if area < max(_MIN_AREA, _KEEP_FRACTION * loops[0][0]):
            break
        scaled = [(origin[0] + x * cell_size[0], origin[1] + y * cell_size[1]) for x, y in loop]
        kept = simplify(scaled, tolerance)
        if len(kept) >= 3:
            result.append([round(v, 2) for point in kept for v in point])
    return result
