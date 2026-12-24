# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""一批图自动标：每个词找一遍，重复的留更像的，坏图跳过。模型是假的，不用装 torch。"""
from __future__ import annotations

import json
import sys
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pytest
from test_annotator import FakeImage, FakeModel, mask

from oi_tools import worker
from oi_tools.prelabel import prelabel
from oi_tools.worker import JobError

PROMPTS = [{"class_id": 1, "text": "hole"}, {"class_id": 2, "text": "scratch"}]
LEFT, RIGHT = (0.1, 0.2, 0.3, 0.6), (0.5, 0.2, 0.7, 0.6)


class WordModel(FakeModel):
    """每个词找到什么写死。"""

    found = {"hole": [(LEFT, 0.9), (RIGHT, 0.6)], "scratch": [(RIGHT, 0.8)]}

    def find(self, features: Any, boxes: Any, exclude: Any, text: Any, threshold: float) -> Any:
        assert (boxes, exclude) == ([], [])
        masks = []
        for box, score in self.found[text]:
            if score > threshold:
                masks.append(SimpleNamespace(**{**vars(mask(box)), "score": score}))
        return masks


def read(path: Path) -> Any:
    if "bad" in path.name:
        raise JobError("bad_image", f"{path.name}: cannot read the image")
    return FakeImage()


def make_images(folder: Path, *names: str) -> list[str]:
    for name in names:
        (folder / name).parent.mkdir(parents=True, exist_ok=True)
        (folder / name).write_bytes(b"1")
    return list(names)


def test_every_word_on_every_image(tmp_path: Path) -> None:
    images = make_images(tmp_path, "图/1.png", "bad.png", "2.png")
    model, seen = WordModel(), []
    result = prelabel(
        model, tmp_path, images, PROMPTS, 0.5, tmp_path, lambda *n: seen.append(n), read
    )
    assert result == {"images": 2, "objects": 4}
    assert seen == [(1, 3), (2, 3), (3, 3)]
    assert len(model.encoded) == 2  # 一张图只算一次特征
    saved = json.loads((tmp_path / "suggestions.json").read_text(encoding="utf-8"))["images"]
    assert [(i["path"], i["width"], i["height"]) for i in saved] == [
        ("图/1.png", 400, 200),
        ("2.png", 400, 200),
    ]
    # 右边那个两个词都找到了，留更像的划痕。
    objects = saved[0]["objects"]
    assert [(o["class_id"], o["score"]) for o in objects] == [(1, 0.9), (2, 0.8)]
    assert objects[1]["box"] == pytest.approx([200, 40, 80, 80])
    assert objects[1]["polygons"]

    # 分数低的不要；什么都没找到的图也记下来。
    result = prelabel(
        model, tmp_path, ["2.png"], PROMPTS[:1], 0.95, tmp_path, lambda *n: None, read
    )
    assert result == {"images": 0, "objects": 0}
    saved = json.loads((tmp_path / "suggestions.json").read_text(encoding="utf-8"))["images"]
    assert saved == [{"path": "2.png", "width": 400, "height": 200, "objects": []}]


def test_other_errors_stop_the_job(tmp_path: Path) -> None:
    def broken(path: Path) -> Any:
        raise JobError("environment_broken", "no codec")

    images = make_images(tmp_path, "1.png")
    with pytest.raises(JobError, match="no codec"):
        prelabel(WordModel(), tmp_path, images, PROMPTS, 0.5, tmp_path, lambda *n: None, broken)


def test_worker_task(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    from oi_tools import prelabel as prelabeling

    asked: dict[str, Any] = {}

    def fake(model: Any, **options: Any) -> dict[str, int]:
        options["on_image"](1, 4)
        asked.update(options, model=model)
        return {"images": 1, "objects": 2}

    monkeypatch.setattr(prelabeling, "prelabel", fake)
    models = SimpleNamespace(load_model=lambda *args: args)
    monkeypatch.setitem(sys.modules, "oi_tools.sam_models", models)
    sent: list[dict[str, Any]] = []
    channel = worker.Channel(lambda data: sent.append(json.loads(data)))
    monkeypatch.setattr(worker, "_PROGRESS_INTERVAL_SEC", 0)
    job = {
        "model": "sam3",
        "weights": str(tmp_path / "sam3.safetensors"),
        "files": str(tmp_path),
        "images": ["1.png"],
        "prompts": PROMPTS,
        "threshold": 0.5,
    }
    assert worker.TASKS["prelabel"](job, tmp_path, channel) == {"images": 1, "objects": 2}
    assert asked["model"] == ("sam3", tmp_path / "sam3.safetensors", "auto")
    assert (asked["images"], asked["files"], asked["out"]) == (["1.png"], tmp_path, tmp_path)
    assert [m["stage"] for m in sent] == ["prepare", "label", "label"]
    assert sent[-1]["fraction"] == 0.25 and sent[-1]["remaining_sec"] >= 0
