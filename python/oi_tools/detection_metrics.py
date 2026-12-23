# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""检测模型在验证集上的漏检、误报、AP50 和建议阈值（只用标准库）。

解码规则和 C++ 算子 detect.rf_detr 相同：按得分取前 K 个（查询，类别）组合，得分严格大于阈值的才算，
落在空类别槽位上的丢掉，框裁到图内。框一律是占图宽、图高的比例（左、上、右、下）；IoU 不受拉伸影响。
"""
from __future__ import annotations

import math
from collections.abc import Sequence
from dataclasses import dataclass

from oi_tools.detection_data import LabeledObject

MATCH_IOU = 0.5  # 框和标注重叠到这个程度才算找到
TABLE_THRESHOLDS: tuple[float, ...] = (0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9)

Box = tuple[float, float, float, float]


@dataclass(frozen=True)
class Detection:
    class_index: int
    score: float
    box: Box


@dataclass(frozen=True)
class ImageMatches:
    """一张图的配对结果。

    found_scores 和标注的目标一一对应：找到它的那个框的得分，没有框对上时是 None。
    false_scores 是没有对上任何目标的框：(类别下标, 得分)。
    """

    object_classes: tuple[int, ...]
    found_scores: tuple[float | None, ...]
    false_scores: tuple[tuple[int, float], ...]

    def missed(self, threshold: float) -> list[int]:
        """这个阈值下漏掉的目标的类别。"""
        return [
            c
            for c, score in zip(self.object_classes, self.found_scores, strict=True)
            if score is None or score <= threshold
        ]

    def false_alarms(self, threshold: float) -> list[int]:
        """这个阈值下误报的框的类别。"""
        return [c for c, score in self.false_scores if score > threshold]


def _sigmoid(value: float) -> float:
    if value >= 0:
        return 1.0 / (1.0 + math.exp(-value))
    exp = math.exp(value)
    return exp / (1.0 + exp)


def decode_outputs(
    dets: Sequence[Sequence[float]],
    labels: Sequence[Sequence[float]],
    classes: Sequence[str],
    max_detections: int,
) -> list[Detection]:
    """把模型的 dets [Q, 4]（中心 x、y、宽、高，0~1）和 labels [Q, C]（logits）解码成检测框。"""
    pairs = [
        (-_sigmoid(float(logit)), query * len(classes) + class_index)
        for query, row in enumerate(labels)
        for class_index, logit in enumerate(row)
    ]
    pairs.sort()
    if max_detections > 0:
        del pairs[max_detections:]
    result: list[Detection] = []
    for negative_score, flat_index in pairs:
        query, class_index = divmod(flat_index, len(classes))
        if classes[class_index]:
            cx, cy, w, h = (float(v) for v in dets[query])
            corners = (cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2)
            left, top, right, bottom = (min(max(v, 0.0), 1.0) for v in corners)
            box = (left, top, right, bottom)
            result.append(Detection(class_index, -negative_score, box))
    return result


def box_iou(a: Box, b: Box) -> float:
    width = min(a[2], b[2]) - max(a[0], b[0])
    height = min(a[3], b[3]) - max(a[1], b[1])
    if width <= 0 or height <= 0:
        return 0.0
    overlap = width * height
    union = (a[2] - a[0]) * (a[3] - a[1]) + (b[2] - b[0]) * (b[3] - b[1]) - overlap
    return overlap / union


def match_image(
    objects: Sequence[LabeledObject], detections: Sequence[Detection]
) -> ImageMatches:
    """按得分从高到低，把每个框配给同类别里重叠最大、还没被配走的目标。

    得分低的框抢不走得分高的框的目标，所以一次配对的结果对所有阈值都成立。
    """
    found: list[float | None] = [None] * len(objects)
    false_scores: list[tuple[int, float]] = []
    for det in sorted(detections, key=lambda d: -d.score):
        best, best_iou = -1, MATCH_IOU
        for index, obj in enumerate(objects):
            if found[index] is None and obj.class_index == det.class_index:
                iou = box_iou(obj.box, det.box)
                if iou >= best_iou:
                    best, best_iou = index, iou
        if best >= 0:
            found[best] = det.score
        else:
            false_scores.append((det.class_index, det.score))
    classes = tuple(obj.class_index for obj in objects)
    return ImageMatches(classes, tuple(found), tuple(false_scores))


def average_precision(matches: Sequence[ImageMatches], class_index: int) -> float | None:
    """一个类别的 AP50，按 COCO 的 101 点插值；验证集里没有这个类别时返回 None。"""
    total = sum(m.object_classes.count(class_index) for m in matches)
    if total == 0:
        return None
    scored = [
        (score, True)
        for m in matches
        for c, score in zip(m.object_classes, m.found_scores, strict=True)
        if c == class_index and score is not None
    ]
    scored += [(s, False) for m in matches for c, s in m.false_scores if c == class_index]
    scored.sort(key=lambda item: -item[0])
    recalls: list[float] = []
    precisions: list[float] = []
    hits = 0
    for count, (_, hit) in enumerate(scored, start=1):
        hits += hit
        recalls.append(hits / total)
        precisions.append(hits / count)
    for i in range(len(precisions) - 2, -1, -1):
        precisions[i] = max(precisions[i], precisions[i + 1])
    ap, position = 0.0, 0
    for step in range(101):
        while position < len(recalls) and recalls[position] < step / 100:
            position += 1
        if position == len(recalls):
            break
        ap += precisions[position]
    return ap / 101


def suggest_threshold(matches: Sequence[ImageMatches]) -> float | None:
    """漏检加误报最少的阈值；一样少时取漏检少的，再取余量最大的一段的中点。

    一个目标都没找到时返回 None。
    """
    found = [s for m in matches for s in m.found_scores if s is not None]
    if not found:
        return None
    missed = sum(len(m.object_classes) for m in matches) - len(found)
    false_alarms = sum(len(m.false_scores) for m in matches)
    per_score: dict[float, list[int]] = {}
    for score in found:
        per_score.setdefault(score, [0, 0])[0] += 1
    for m in matches:
        for _, score in m.false_scores:
            per_score.setdefault(score, [0, 0])[1] += 1

    edges = [0.0, *sorted(per_score), 1.0]
    best: tuple[int, int, float] | None = None
    threshold = 0.5
    for low, high in zip(edges, edges[1:], strict=False):
        # 阈值落在 [low, high) 时，得分等于 low 的框也被去掉。
        lost, removed = per_score.get(low, (0, 0))
        missed += lost
        false_alarms -= removed
        key = (missed + false_alarms, missed, low - high)
        if best is None or key < best:
            best, threshold = key, (low + high) / 2
    return threshold


def class_table(
    matches: Sequence[ImageMatches], classes: Sequence[str], threshold: float
) -> list[dict[str, object]]:
    """每个类别一行：目标数、找到、漏检、误报、AP50。"""
    rows: list[dict[str, object]] = []
    for index, name in enumerate(classes):
        total = sum(m.object_classes.count(index) for m in matches)
        missed = sum(m.missed(threshold).count(index) for m in matches)
        rows.append(
            {
                "class": name,
                "objects": total,
                "found": total - missed,
                "missed": missed,
                "false_alarms": sum(m.false_alarms(threshold).count(index) for m in matches),
                "ap50": average_precision(matches, index),
            }
        )
    return rows


def threshold_table(matches: Sequence[ImageMatches]) -> list[dict[str, float | int]]:
    """几个固定阈值下的漏检和误报，方便在“宁可误报”和“宁可漏检”之间取舍。"""
    return [
        {
            "threshold": t,
            "missed": sum(len(m.missed(t)) for m in matches),
            "false_alarms": sum(len(m.false_alarms(t)) for m in matches),
        }
        for t in TABLE_THRESHOLDS
    ]
