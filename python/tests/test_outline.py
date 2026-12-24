# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""掩膜转轮廓：准不准、碰到图边、几块、洞、对角相连。"""
from __future__ import annotations

import math
from collections.abc import Callable

import pytest

from oi_tools.outline import crossing_cells, polygons, simplify


def grid(width: int, height: int, score: Callable[[float, float], float]) -> list[list[float]]:
    """score 给出 (x, y) 处的分数，每格取中心。"""
    return [[score(x + 0.5, y + 0.5) for x in range(width)] for y in range(height)]


def trace(values: list[list[float]], origin=(0.0, 0.0), cell=(1.0, 1.0)) -> list[list[float]]:
    return polygons(crossing_cells(values), origin, cell)


def area(polygon: list[float]) -> float:
    points = list(zip(polygon[::2], polygon[1::2], strict=True))
    return 0.5 * sum(
        x0 * y1 - x1 * y0
        for (x0, y0), (x1, y1) in zip(points, points[1:] + points[:1], strict=True)
    )


def box(polygon: list[float]) -> tuple[float, float, float, float]:
    return min(polygon[::2]), min(polygon[1::2]), max(polygon[::2]), max(polygon[1::2])


def test_circle_is_traced_finer_than_one_cell() -> None:
    circle = grid(64, 48, lambda x, y: 15.3 - math.hypot(x - 30.2, y - 22.7))
    (outline,) = trace(circle, origin=(100.0, 50.0), cell=(8.0, 8.0))
    for x, y in zip(outline[::2], outline[1::2], strict=True):
        # 一格 8 个像素，误差不到一格的十分之一。
        assert math.hypot(x - 100 - 30.2 * 8, y - 50 - 22.7 * 8) == pytest.approx(122.4, abs=0.8)
    assert area(outline) == pytest.approx(math.pi * 122.4**2, rel=0.03)
    assert len(outline) // 2 < 40


def test_object_touching_the_border_ends_on_the_border() -> None:
    half = grid(32, 16, lambda x, y: min(x - 20.25, 3.0))
    (outline,) = trace(half, cell=(10.0, 10.0))
    assert box(outline) == (202.5, 0, 320, 160)
    assert area(outline) == pytest.approx(117.5 * 160, rel=0.02)


def test_everything_and_nothing() -> None:
    (outline,) = trace(grid(10, 6, lambda x, y: 3.0), origin=(5.0, 5.0), cell=(2.0, 2.0))
    assert box(outline) == (5, 5, 25, 17)
    assert trace(grid(10, 6, lambda x, y: -3.0)) == []
    assert trace(grid(10, 6, lambda x, y: 0.0)) == []


def test_pieces_are_sorted_and_specks_are_dropped() -> None:
    def score(x: float, y: float) -> float:
        large = 8 - max(abs(x - 10), abs(y - 10))
        small = 3 - max(abs(x - 30), abs(y - 10))
        speck = 1 - max(abs(x - 30), abs(y - 25))
        return max(large, small, speck)

    outlines = trace(grid(40, 40, score))
    assert [round(box(o)[0]) for o in outlines] == [2, 27]


def test_holes_belong_to_the_object() -> None:
    ring = grid(40, 40, lambda x, y: 5 - abs(math.hypot(x - 20, y - 20) - 10))
    (outline,) = trace(ring)
    assert area(outline) == pytest.approx(math.pi * 15**2, rel=0.03)


@pytest.mark.parametrize(("other", "pieces"), [(-0.5, 1), (-2.0, 2)])
def test_diagonal_cells_join_when_the_middle_is_inside(other: float, pieces: int) -> None:
    def score(x: float, y: float) -> float:
        return 1.0 if (x < 4) == (y < 4) and 1 < x < 7 and 1 < y < 7 else other

    assert len(trace(grid(8, 8, score))) == pieces


def test_simplify_keeps_corners() -> None:
    square = [(float(x), 0.0) for x in range(10)] + [(10.0, float(y)) for y in range(10)]
    square += [(10.0 - x, 10.0) for x in range(10)] + [(0.0, 10.0 - y) for y in range(10)]
    assert simplify(square, 0.1) == [(0, 0), (10, 0), (10, 10), (0, 10)]
    # 从一条边的中间开始也一样，只多留起点。
    assert len(simplify(square[5:] + square[:5], 0.1)) == 5
