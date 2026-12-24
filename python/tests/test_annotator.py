# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""标注助手：坐标换算、特征只算一次、显存不够、和服务怎么说话。模型是假的，不用装 torch。"""
from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pytest

from oi_tools import annotator
from oi_tools.annotator import Annotator, read_image
from oi_tools.outline import crossing_cells
from oi_tools.worker import EXIT_FAILED, EXIT_ORPHANED, JobError

SIZE = (400, 200)


class FakeImage:
    size = SIZE

    def resize(self, size: Any, resample: int, box: Any) -> Any:
        assert size == (64, 64)
        return box


class FakeModel:
    """特征就是看的那一块。segment 画出给它的框，find 把每个框原样画出来。"""

    device = "cpu"
    input_size = 64
    keep = 2

    def __init__(self, can_find: bool = True) -> None:
        self.can_find = can_find
        self.encoded: list[Any] = []
        self.asked: list[Any] = []

    def encode(self, image: Any) -> Any:
        self.encoded.append(image)
        return image

    def segment(self, features: Any, points: Any, box: Any) -> Any:
        self.asked.append((features, points, box))
        return mask(box) if box else mask((2, 2, 3, 3))

    def find(self, features: Any, boxes: Any, exclude: Any, text: Any, threshold: float) -> Any:
        self.asked.append((features, boxes, exclude, text, threshold))
        return [mask(b) for b in boxes] + [mask((2, 2, 3, 3))]


def mask(box: tuple[float, float, float, float]) -> Any:
    """20 x 10 格的掩膜，目标是这个框（0~1），边正好落在框上。"""

    def inside(x: float, y: float) -> float:
        x0, y0, x1, y1 = box[0] * 20, box[1] * 10, box[2] * 20, box[3] * 10
        return min(x - x0, x1 - x, y - y0, y1 - y)

    cells = crossing_cells([[inside(x + 0.5, y + 0.5) for x in range(20)] for y in range(10)])
    return SimpleNamespace(cells=cells, grid=(20, 10), score=0.87654)


@pytest.fixture
def image(tmp_path: Path) -> str:
    path = tmp_path / "图 1.png"
    path.write_bytes(b"1")
    return str(path)


def helper(model: FakeModel) -> tuple[Annotator, list[Path]]:
    opened: list[Path] = []

    def read(path: Path) -> Any:
        opened.append(path)
        return FakeImage()

    return Annotator(model, read), opened


def test_segment_in_a_region(image: str) -> None:
    model = FakeModel()
    helper_, _ = helper(model)
    request = {
        "method": "segment",
        "image": image,
        "region": [100, 50, 200, 100],
        "points": [[200, 100, 1], [100, 150, 0]],
        "box": [150, 70, 100, 60],
    }
    found = helper_.handle(request)["object"]
    region, points, box = model.asked[0]
    assert region == (100, 50, 300, 150)
    assert points == [(0.5, 0.5, True), (0.0, 1.0, False)]
    assert box == pytest.approx((0.25, 0.2, 0.75, 0.8))
    # 模型说的就是给它的框，换回原图还是那个框。
    assert found["box"] == pytest.approx([150, 70, 100, 60], abs=0.01)
    assert found["score"] == 0.8765
    (outline,) = found["polygons"]
    assert min(outline[::2]) == found["box"][0]


def test_nothing_found(image: str) -> None:
    helper_, _ = helper(FakeModel())
    request = {"method": "segment", "image": image, "points": [[5, 5, 1]], "box": None}
    assert helper_.handle(request) == {"object": None}


def test_find(image: str) -> None:
    model = FakeModel()
    helper_, _ = helper(model)
    request = {
        "method": "find",
        "image": image,
        "region": None,
        "boxes": [[100, 40, 100, 80]],
        "exclude": [[-20, 100, 60, 200]],
        "text": "hole",
        "threshold": 0.4,
    }
    objects = helper_.handle(request)["objects"]
    assert [o["box"] for o in objects] == [pytest.approx([100, 40, 100, 80], abs=0.01)]
    region, _, exclude, text, threshold = model.asked[0]
    assert region == (0, 0, *SIZE)
    assert exclude == [(0.0, 0.5, 0.1, 1.0)]  # 出了图的部分裁掉
    assert (text, threshold) == ("hole", 0.4)

    helper_, _ = helper(FakeModel(can_find=False))
    with pytest.raises(JobError) as error:
        helper_.handle(request)
    assert error.value.reason == "not_supported"


@pytest.mark.parametrize(
    ("asked", "used"),
    [
        ([-10.4, -10, 50, 50], (0, 0, 40, 40)),
        ([390, 190, 100, 100], (390, 190, 400, 200)),
        ([500, 500, 10, 10], (399, 199, 400, 200)),  # 整个在图外面，也不能是空的
        ([10.4, 10.4, 0.2, 0.2], (10, 10, 11, 11)),
    ],
)
def test_region_stays_inside_the_image(image: str, asked: Any, used: Any) -> None:
    model = FakeModel()
    helper(model)[0].handle({"method": "prepare", "image": image, "region": asked})
    assert model.encoded == [used]


def test_an_image_is_encoded_once(image: str) -> None:
    model = FakeModel()
    helper_, opened = helper(model)

    def prepare(region: Any = None) -> None:
        assert helper_.handle({"method": "prepare", "image": image, "region": region}) == {}

    prepare()
    helper_.handle({"method": "segment", "image": image, "points": [[5, 5, 1]], "box": None})
    assert (len(model.encoded), len(opened)) == (1, 1)
    prepare([0, 0, 100, 100])
    prepare()
    prepare([0, 0, 50, 50])  # 只留两份，挤掉最久没用的
    prepare()
    assert (len(model.encoded), len(opened)) == (3, 1)
    prepare([0, 0, 100, 100])
    assert (len(model.encoded), len(opened)) == (4, 1)
    Path(image).write_bytes(b"changed")  # 换了一张同名的图
    prepare()
    assert (len(model.encoded), len(opened)) == (5, 2)


def test_out_of_memory_is_tried_once_more(image: str) -> None:
    class Small(FakeModel):
        failures = 1

        def encode(self, image: Any) -> Any:
            super().encode(image)
            if len(self.encoded) <= self.failures:
                raise RuntimeError("CUDA out of memory. Tried to allocate 2.00 GiB")
            return image

    model = Small()
    helper(model)[0].handle({"method": "prepare", "image": image})
    assert len(model.encoded) == 2

    model = Small()
    model.failures = 9
    with pytest.raises(RuntimeError, match="out of memory"):
        helper(model)[0].handle({"method": "prepare", "image": image})
    assert len(model.encoded) == 2


def test_missing_image(tmp_path: Path) -> None:
    with pytest.raises(JobError) as error:
        helper(FakeModel())[0].handle({"method": "prepare", "image": str(tmp_path / "x.png")})
    assert error.value.reason == "bad_image"


def test_read_image(tmp_path: Path) -> None:
    pil = pytest.importorskip("PIL.Image")
    deep = pil.new("I;16", (3, 2), 0x8040)
    deep.save(tmp_path / "16.png")
    image = read_image(tmp_path / "16.png")
    assert (image.mode, image.size, image.getpixel((0, 0))) == ("RGB", (3, 2), (128, 128, 128))
    exif = pil.Exif()
    exif[0x0112] = 6  # 拍的时候相机转了 90 度
    pil.new("L", (30, 20)).save(tmp_path / "turned.jpg", exif=exif)
    assert read_image(tmp_path / "turned.jpg").size == (20, 30)
    (tmp_path / "bad.png").write_bytes(b"not an image")
    with pytest.raises(JobError) as error:
        read_image(tmp_path / "bad.png")
    assert error.value.reason == "bad_image"


# 顶掉模型和读图，再照正常的办法起。
FAKE = """
import sys, types
sys.path.insert(0, sys.argv.pop(1))
import test_annotator as t
from oi_tools import annotator
def load_model(name, weights, device):
    print("一行打印")
    if name == "bad":
        raise RuntimeError("the weights do not fit")
    assert (name, str(weights), device) == ("sam2.1-tiny", "w", "auto")
    return t.FakeModel(can_find=False)
sys.modules["oi_tools.sam_models"] = types.SimpleNamespace(load_model=load_model)
annotator.read_image = lambda path: t.FakeImage()
sys.exit(annotator.main())
"""


def start(tmp_path: Path, **fields: Any) -> subprocess.Popen[bytes]:
    job = {"format": annotator.FORMAT, "version": 1, "model": "sam2.1-tiny", "weights": "w"}
    path = tmp_path / "annotator.json"
    path.write_text(json.dumps({**job, "device": "auto", **fields}), encoding="utf-8")
    command = [sys.executable, "-X", "utf8", "-u", "-c", FAKE, str(Path(__file__).parent)]
    return subprocess.Popen(
        [*command, str(path)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )


def test_talking_to_the_service(tmp_path: Path, image: str) -> None:
    process = start(tmp_path)
    assert process.stdin is not None and process.stdout is not None
    assert json.loads(process.stdout.readline()) == {
        "type": "ready",
        "device": "cpu",
        "can_find": False,
    }
    segment = {"id": 1, "method": "segment", "image": image, "points": [], "box": [40, 20, 80, 60]}
    lost = {**segment, "id": 2, "image": image + "x"}
    find = {**segment, "id": 3, "method": "find", "boxes": [], "exclude": [], "threshold": 0.5}
    lines = [json.dumps(r, ensure_ascii=False).encode() + b"\n" for r in (segment, lost, find)]
    # 一次写进去几条，和一条分两次写，都要认得。
    process.stdin.write(b"".join(lines)[:-20])
    process.stdin.flush()
    first, second = (json.loads(process.stdout.readline()) for _ in range(2))
    process.stdin.write(b"".join(lines)[-20:])
    process.stdin.flush()
    third = json.loads(process.stdout.readline())
    assert (first["type"], first["id"]) == ("reply", 1)
    assert first["result"]["object"]["box"] == pytest.approx([40, 20, 80, 60], abs=0.01)
    assert (second["id"], second["error"]["reason"]) == (2, "bad_image")
    assert (third["id"], third["error"]["reason"]) == (3, "not_supported")
    process.stdin.close()
    assert process.wait(30) == EXIT_ORPHANED
    assert process.stdout.read() == b""


@pytest.mark.parametrize("change", [{"model": "bad"}, {"version": 2}])
def test_cannot_start(tmp_path: Path, change: dict[str, Any]) -> None:
    process = start(tmp_path, **change)
    assert process.stdout is not None
    (line,) = process.stdout.read().splitlines()
    assert process.wait(30) == EXIT_FAILED
    assert json.loads(line)["type"] == "error"
