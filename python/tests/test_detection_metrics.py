# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""oi_tools.detection_metrics 的测试：解码、配对、AP50 和建议阈值（只用标准库）。"""
from __future__ import annotations

import math

import pytest

from oi_tools import detection_metrics as dm
from oi_tools.detection_data import LabeledObject

HOLE, SCRATCH = 0, 1
LEFT = (0.1, 0.1, 0.3, 0.3)
RIGHT = (0.6, 0.6, 0.8, 0.8)


def logit(score: float) -> float:
    return math.log(score / (1.0 - score))


def obj(class_index: int, box: dm.Box) -> LabeledObject:
    return LabeledObject(class_index, box)


def test_decode_takes_top_scores_and_skips_empty_slots() -> None:
    dets = [[0.5, 0.5, 0.2, 0.4], [0.2, 0.25, 0.6, 0.5]]  # 第二个框超出左边，裁到图内
    labels = [[logit(0.6), logit(0.95), logit(0.2)], [logit(0.3), logit(0.1), logit(0.8)]]
    # 第 2 个槽位是空类别：它占前 K 的名额，但不输出（和 C++ 的 selectQueries 相同）。
    result = dm.decode_outputs(dets, labels, ["孔", "", "划痕"], max_detections=3)
    assert [(d.class_index, round(d.score, 6)) for d in result] == [(2, 0.8), (0, 0.6)]
    assert result[0].box == pytest.approx((0.0, 0.0, 0.5, 0.5))
    assert result[1].box == pytest.approx((0.4, 0.3, 0.6, 0.7))


def test_decode_without_limit_and_with_extreme_logits() -> None:
    result = dm.decode_outputs([[0.5, 0.5, 1.0, 1.0]], [[-1000.0, 1000.0]], ["a", "b"], 0)
    assert [(d.class_index, d.score) for d in result] == [(1, 1.0), (0, 0.0)]


def test_box_iou() -> None:
    assert dm.box_iou((0, 0, 1, 1), (0, 0, 1, 1)) == 1.0
    assert dm.box_iou((0, 0, 1, 1), (0.5, 0, 1.5, 1)) == pytest.approx(1 / 3)
    assert dm.box_iou((0, 0, 1, 1), (1, 0, 2, 1)) == 0.0


def test_match_prefers_high_scores_and_same_class() -> None:
    match = dm.match_image(
        [obj(HOLE, LEFT), obj(SCRATCH, RIGHT)],
        [
            dm.Detection(HOLE, 0.6, LEFT),  # 同一个孔的第二个框，算误报
            dm.Detection(HOLE, 0.9, LEFT),
            dm.Detection(HOLE, 0.7, RIGHT),  # 位置对、类别错，算误报
        ],
    )
    assert match.found_scores == (0.9, None)
    assert match.false_scores == ((HOLE, 0.7), (HOLE, 0.6))
    assert match.missed(0.5) == [SCRATCH]
    # 得分必须大于阈值，等于不算。
    assert match.missed(0.9) == [HOLE, SCRATCH]
    assert match.false_alarms(0.6) == [HOLE]


def test_average_precision() -> None:
    perfect = [dm.ImageMatches((HOLE,), (0.9,), ((SCRATCH, 0.95),))]
    assert dm.average_precision(perfect, HOLE) == pytest.approx(1.0)
    assert dm.average_precision(perfect, SCRATCH) is None
    # 两个孔：0.9 对、0.8 误报、0.7 对。召回到 0.5 时精度 1，到 1.0 时精度 2/3。
    mixed = [dm.ImageMatches((HOLE, HOLE), (0.9, 0.7), ((HOLE, 0.8),))]
    assert dm.average_precision(mixed, HOLE) == pytest.approx((51 * 1.0 + 50 * 2 / 3) / 101)
    nothing = [dm.ImageMatches((HOLE,), (None,), ())]
    assert dm.average_precision(nothing, HOLE) == 0.0


def test_suggest_threshold_picks_middle_of_widest_gap() -> None:
    matches = [dm.ImageMatches((HOLE, HOLE), (0.9, 0.8), ((HOLE, 0.3), (HOLE, 0.1)))]
    assert dm.suggest_threshold(matches) == pytest.approx(0.55)


def test_suggest_threshold_prefers_false_alarm_over_miss() -> None:
    # 阈值 0.45 时误报 1 个，0.7 时漏检 1 个，总数一样：选漏检少的。
    matches = [dm.ImageMatches((HOLE, HOLE), (0.8, 0.5), ((HOLE, 0.6), (HOLE, 0.4)))]
    assert dm.suggest_threshold(matches) == pytest.approx(0.45)


def test_suggest_threshold_without_any_hit() -> None:
    assert dm.suggest_threshold([dm.ImageMatches((HOLE,), (None,), ((HOLE, 0.4),))]) is None


def test_tables() -> None:
    matches = [
        dm.ImageMatches((HOLE, SCRATCH), (0.9, 0.35), ((HOLE, 0.55),)),
        dm.ImageMatches((), (), ((SCRATCH, 0.2),)),
    ]
    rows = dm.class_table(matches, ["孔", "划痕"], 0.5)
    keys = ("class", "objects", "found", "missed", "false_alarms")
    assert [tuple(row[key] for key in keys) for row in rows] == [
        ("孔", 1, 1, 0, 1),
        ("划痕", 1, 0, 1, 0),
    ]
    table = {row["threshold"]: row for row in dm.threshold_table(matches)}
    assert (table[0.1]["missed"], table[0.1]["false_alarms"]) == (0, 2)
    assert (table[0.5]["missed"], table[0.5]["false_alarms"]) == (1, 1)
    assert (table[0.9]["missed"], table[0.9]["false_alarms"]) == (2, 0)
