# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""标注用的分割模型 SAM 2.1、SAM 3。只用来标注，不进产线推理（AGENTS.md 第 1 节第 4 条）。

模型代码是 transformers 里的（Apache-2.0），配置就是它的默认值，不联网。权重是 Hugging Face 上的
model.safetensors，由调用的人给路径。坐标都按图的宽、高归一到 0~1：不管图多大、什么比例，都先缩成
模型要的正方形，这也是 SAM 官方的做法。
"""
from __future__ import annotations

import base64
import contextlib
import gzip
import json
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import torch
from PIL import Image
from safetensors.torch import load_file

from oi_tools.outline import Cell

Box = tuple[float, float, float, float]  # 左、上、右、下

SAM2_MODELS = ("sam2.1-tiny", "sam2.1-base-plus")
SAM3_MODEL = "sam3"

_MERGES_FILE = Path(__file__).with_name("clip_merges.json")
# 没给文字时 SAM 3 用的提示词，见 transformers 的 Sam3Processor。
_NO_TEXT = "visual"


class BadWeightsError(RuntimeError):
    """权重和模型对不上。"""


@dataclass(frozen=True)
class Mask:
    """掩膜的边界（见 outline.py）、掩膜有几格宽、几格高，和有多大把握（0~1）。"""

    cells: list[Cell]
    grid: tuple[int, int]
    score: float


def _to_mask(logits: torch.Tensor, score: float) -> Mask:
    """只把边界经过的格子拿出来，别的不用从显卡上搬。"""
    values = torch.nan_to_num(logits.float())
    # 图外一圈取图边那格的相反数，同 outline.crossing_cells。
    padded = torch.nn.functional.pad(values[None, None], (1, 1, 1, 1), mode="replicate")[0, 0]
    inner = padded[1:-1, 1:-1].clone()
    padded = -padded.abs()
    padded[1:-1, 1:-1] = inner
    corners = torch.stack(
        (padded[:-1, :-1], padded[:-1, 1:], padded[1:, 1:], padded[1:, :-1]), dim=-1
    )
    count = (corners > 0).sum(-1)
    at = ((count > 0) & (count < 4)).nonzero()
    rows = corners[at[:, 0], at[:, 1]].tolist()
    cells = [(x - 1, y - 1, *v) for (y, x), v in zip(at.tolist(), rows, strict=True)]
    height, width = values.shape
    return Mask(cells, (width, height), score)


def _pixels(image: Image.Image, mean: Sequence[float], std: Sequence[float]) -> torch.Tensor:
    """image 是缩好的 RGB 图。"""
    raw = torch.frombuffer(bytearray(image.tobytes()), dtype=torch.uint8)
    chw = raw.view(image.height, image.width, 3).permute(2, 0, 1).float() / 255
    offset, scale = (torch.tensor(v).view(3, 1, 1) for v in (mean, std))
    return ((chw - offset) / scale)[None]


def _strip(state: Mapping[str, torch.Tensor], prefixes: Mapping[str, str]) -> dict[str, Any]:
    """取出有这些前缀的，换成别的前缀。"""
    return {
        new + key.removeprefix(old): value
        for old, new in prefixes.items()
        for key, value in state.items()
        if key.startswith(old)
    }


def _build(model_class: Any, config: Any, state: dict[str, torch.Tensor]) -> Any:
    model, info = model_class.from_pretrained(
        None, config=config, state_dict=state, dtype=torch.float32, output_loading_info=True
    )
    if info["missing_keys"] or info["mismatched_keys"]:
        some = sorted(map(str, [*info["missing_keys"], *info["mismatched_keys"]]))[:3]
        raise BadWeightsError(f"the weights do not fit {model_class.__name__}: {some}")
    return model.eval()


class _ClickModel:
    """点一下出轮廓。SAM 2.1 和 SAM 3 的这一半接口一样。"""

    def __init__(self, model: Any, size: int, device: str) -> None:
        self._model = model
        self._size = size
        self._device = device

    def segment(
        self, embeddings: Any, points: Sequence[tuple[float, float, bool]], box: Box | None
    ) -> Mask:
        prompts: dict[str, torch.Tensor] = {}
        if points:
            xy = [[x * self._size, y * self._size] for x, y, _ in points]
            prompts["input_points"] = torch.tensor([[xy]], device=self._device)
            labels = [[[int(wanted) for *_, wanted in points]]]
            prompts["input_labels"] = torch.tensor(labels, device=self._device)
        if box is not None:
            scaled = [v * self._size for v in box]
            prompts["input_boxes"] = torch.tensor([[scaled]], device=self._device)
        # 只点了一下时说不准要的是零件还是上面的一小块，出三个，取最有把握的。
        several = len(points) == 1 and box is None
        out = self._model(image_embeddings=embeddings, multimask_output=several, **prompts)
        scores = out.iou_scores[0, 0].float()
        best = int(scores.argmax())
        return _to_mask(out.pred_masks[0, 0, best], min(max(float(scores[best]), 0.0), 1.0))


class Sam2:
    """SAM 2.1：点选。"""

    can_find = False
    input_size = 1024
    keep = 8  # 特征留几份，一份约 17 MB

    def __init__(self, name: str, state: Mapping[str, torch.Tensor], device: str) -> None:
        from transformers import Sam2Model

        self.device = device
        self._model = _build(Sam2Model, _sam2_config(name), dict(state)).to(device)
        self._click = _ClickModel(self._model, self.input_size, device)

    @torch.inference_mode()
    def encode(self, image: Image.Image) -> Any:
        pixels = _pixels(image, (0.485, 0.456, 0.406), (0.229, 0.224, 0.225)).to(self.device)
        return self._model.get_image_embeddings(pixels)

    @torch.inference_mode()
    def segment(
        self, features: Any, points: Sequence[tuple[float, float, bool]], box: Box | None
    ) -> Mask:
        return self._click.segment(features, points, box)


def _sam2_config(name: str) -> Any:
    from transformers import Sam2Config
    from transformers.models.sam2.configuration_sam2 import Sam2HieraDetConfig, Sam2VisionConfig

    if name == "sam2.1-tiny":
        return Sam2Config()
    # 照抄 facebook/sam2.1-hiera-base-plus 的 config.json。
    widths = [112, 224, 448, 896]
    backbone = Sam2HieraDetConfig(
        hidden_size=widths[0],
        embed_dim_per_stage=widths,
        blocks_per_stage=[2, 3, 16, 3],
        num_attention_heads_per_stage=[2, 4, 8, 16],
        global_attention_blocks=[12, 16, 20],
        window_positional_embedding_background_size=[14, 14],
    )
    return Sam2Config(
        vision_config=Sam2VisionConfig(
            backbone_config=backbone, backbone_channel_list=widths[::-1]
        )
    )


class Sam3:
    """SAM 3：点选，和找出同一张图里相同的。两样共用一个图像编码器，权重只有一份。"""

    can_find = True
    keep = 4  # 一份约 200 MB

    def __init__(
        self,
        state: Mapping[str, torch.Tensor],
        device: str,
        detector_config: Any = None,
        tracker_config: Any = None,
    ) -> None:
        """两个 config 只有测试时给：用很小的模型。"""
        from transformers import Sam3Config, Sam3Model, Sam3TrackerConfig, Sam3TrackerModel

        detector_config = detector_config or Sam3Config()
        tracker_config = tracker_config or Sam3TrackerConfig()
        self.device = device
        self.input_size = detector_config.vision_config.image_size
        self._detector = _build(Sam3Model, detector_config, _strip(state, {"detector_model.": ""}))
        prefixes = {
            "tracker_model.": "",
            "tracker_neck.": "vision_encoder.neck.",
            "detector_model.vision_encoder.backbone.": "vision_encoder.backbone.",
        }
        tracker = _build(Sam3TrackerModel, tracker_config, _strip(state, prefixes))
        tracker.vision_encoder.backbone = self._detector.vision_encoder.backbone
        self._detector.to(device)
        self._tracker = tracker.to(device)
        self._click = _ClickModel(tracker, self.input_size, device)
        self._tokenizer = _clip_tokenizer()
        self._texts: dict[str, Any] = {}
        # 显卡支持时用 bfloat16 算，快一倍，显存少一半。GTX 16 这类不支持的照旧用 32 位。
        half = device == "cuda" and torch.cuda.is_bf16_supported(including_emulation=False)
        self._half = half

    def _autocast(self) -> contextlib.AbstractContextManager[Any]:
        return torch.autocast(self.device, dtype=torch.bfloat16, enabled=self._half)

    @torch.inference_mode()
    def encode(self, image: Image.Image) -> Any:
        pixels = _pixels(image, (0.5, 0.5, 0.5), (0.5, 0.5, 0.5)).to(self.device)
        with self._autocast():
            found = self._detector.get_vision_features(pixel_values=pixels)
            side = self._tracker.prompt_encoder.image_embedding_size
            hidden = found.last_hidden_state.view(1, *side, -1).permute(0, 3, 1, 2)
            maps, _ = self._tracker.vision_encoder.neck(hidden)
            maps = self._tracker_maps(maps)
        return found, maps

    def _tracker_maps(self, maps: Sequence[torch.Tensor]) -> list[torch.Tensor]:
        """同 Sam3TrackerModel.get_image_embeddings，只是主干已经算过了。"""
        decoder = self._tracker.mask_decoder
        fine, middle, coarse = maps[0], maps[1], maps[2]
        empty = self._tracker.no_memory_embedding.view(1, -1, 1, 1)
        return [decoder.conv_s0(fine), decoder.conv_s1(middle), coarse + empty]

    @torch.inference_mode()
    def segment(
        self, features: Any, points: Sequence[tuple[float, float, bool]], box: Box | None
    ) -> Mask:
        with self._autocast():
            return self._click.segment(features[1], points, box)

    @torch.inference_mode()
    def find(
        self,
        features: Any,
        boxes: Sequence[Box],
        exclude: Sequence[Box],
        text: str | None,
        threshold: float,
    ) -> list[Mask]:
        """找出和 boxes 里一样的（或者 text 说的），从最有把握的开始。"""
        prompts: dict[str, torch.Tensor] = {}
        if boxes or exclude:
            all_boxes = [
                [(x0 + x1) / 2, (y0 + y1) / 2, x1 - x0, y1 - y0]
                for x0, y0, x1, y1 in [*boxes, *exclude]
            ]
            labels = [1] * len(boxes) + [0] * len(exclude)
            prompts["input_boxes"] = torch.tensor([all_boxes], device=self.device)
            prompts["input_boxes_labels"] = torch.tensor([labels], device=self.device)
        with self._autocast():
            words, mask = self._text(text or _NO_TEXT)
            out = self._detector(
                vision_embeds=features[0], text_embeds=words, attention_mask=mask, **prompts
            )
        scores = out.pred_logits[0].float().sigmoid() * out.presence_logits[0].float().sigmoid()
        order = scores.argsort(descending=True)
        order = order[scores[order] > threshold]
        return [_to_mask(out.pred_masks[0, i], float(scores[i])) for i in order]

    def _text(self, text: str) -> tuple[Any, torch.Tensor]:
        """提示词的特征，用过的留着：同一个类别的词要跑很多张图。"""
        if text not in self._texts:
            tokens = self._tokenizer(
                text, padding="max_length", max_length=32, truncation=True, return_tensors="pt"
            ).to(self.device)
            words = self._detector.get_text_features(**tokens, return_dict=True)
            self._texts[text] = (words, tokens["attention_mask"])
        return self._texts[text]


def _clip_tokenizer() -> Any:
    """CLIP 的分词器。词表照 OpenAI 的写法从 merges.txt 推出来，不另外带文件。"""
    from transformers import CLIPTokenizer

    printable = [*range(33, 127), *range(161, 173), *range(174, 256)]
    others = [b for b in range(256) if b not in printable]
    symbols = [chr(b) for b in printable] + [chr(256 + i) for i in range(len(others))]
    packed = json.loads(_MERGES_FILE.read_text(encoding="utf-8"))["merges_txt_gzip_base64"]
    text = gzip.decompress(base64.b64decode(packed)).decode("utf-8")
    merges = [tuple(line.split()) for line in text.splitlines()[1:]]
    names = [*symbols, *(s + "</w>" for s in symbols), *("".join(m) for m in merges)]
    names += ["<|startoftext|>", "<|endoftext|>"]
    return CLIPTokenizer(vocab={name: i for i, name in enumerate(names)}, merges=merges)


def pick_device(device: str) -> str:
    if device != "auto":
        return device
    return "cuda" if torch.cuda.is_available() else "cpu"


def load_model(name: str, weights: Path, device: str) -> Sam2 | Sam3:
    device = pick_device(device)
    state = load_file(weights)
    if name in SAM2_MODELS:
        return Sam2(name, state, device)
    if name == SAM3_MODEL:
        return Sam3(state, device)
    raise ValueError(f"unknown model {name!r}")
