# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""SAM 3 接得对不对：很小的随机模型，和 transformers 里的官方流程比。要装了训练环境才跑。"""
from __future__ import annotations

import copy
from typing import Any

import pytest

torch = pytest.importorskip("torch")
transformers = pytest.importorskip("transformers", minversion="5.27")
pytest.importorskip("PIL")

from oi_tools import sam_models  # noqa: E402

SIZE = 224
SIDE = SIZE // 14  # 一边几块


def tiny_configs() -> tuple[dict[str, Any], dict[str, Any]]:
    backbone = {
        "model_type": "sam3_vit_model",
        "hidden_size": 32,
        "intermediate_size": 64,
        "num_hidden_layers": 2,
        "num_attention_heads": 2,
        "image_size": SIZE,
        "pretrain_image_size": SIZE,
        "window_size": 8,
        "global_attn_indexes": [1],
    }
    vision = {
        "model_type": "sam3_vision_model",
        "backbone_feature_sizes": [[SIDE * k] * 2 for k in (4, 2, 1)],
        "backbone_config": backbone,
    }
    text = {
        "model_type": "clip_text_model",
        "vocab_size": 49408,
        "hidden_size": 32,
        "intermediate_size": 64,
        "projection_dim": 16,
        "num_hidden_layers": 1,
        "num_attention_heads": 2,
        "max_position_embeddings": 32,
        "hidden_act": "gelu",
    }
    prompts = {"image_size": SIZE, "patch_size": 14}
    detector = {"vision_config": vision, "text_config": text}
    tracker = {"vision_config": copy.deepcopy(vision), "prompt_encoder_config": prompts}
    return detector, tracker


@pytest.fixture(scope="module")
def models() -> tuple[Any, Any, Any]:
    """官方的整个模型、用它的权重建起来的、一张图。"""
    from PIL import Image

    detector, tracker = tiny_configs()
    torch.manual_seed(0)
    config = transformers.Sam3VideoConfig(
        detector_config=copy.deepcopy(detector),
        tracker_config={**copy.deepcopy(tracker), "image_size": SIZE},
    )
    official = transformers.Sam3VideoModel(config).eval()
    ours = sam_models.Sam3(
        {name: value.clone() for name, value in official.state_dict().items()},
        "cpu",
        transformers.Sam3Config(**copy.deepcopy(detector)),
        transformers.Sam3TrackerConfig(**copy.deepcopy(tracker)),
    )
    return official, ours, Image.effect_noise((SIZE, SIZE), 60).convert("RGB")


def test_click_features_match_the_official_model(models: tuple[Any, Any, Any]) -> None:
    official, ours, image = models
    _, maps = ours.encode(image)
    pixels = sam_models._pixels(image, (0.5,) * 3, (0.5,) * 3)
    with torch.inference_mode():
        vision = official.detector_model.get_vision_features(pixel_values=pixels)
        flat, _ = official.get_vision_features_for_tracker(vision)
        expected = [
            m.permute(1, 2, 0).view(1, -1, SIDE * k, SIDE * k)
            for m, k in zip(flat, (4, 2, 1), strict=True)
        ]
        expected[2] = expected[2] + official.tracker_model.no_memory_embedding.view(1, -1, 1, 1)
    for ours_map, official_map in zip(maps, expected, strict=True):
        torch.testing.assert_close(ours_map, official_map)
    mask = ours.segment((None, maps), [(0.5, 0.5, True), (0.1, 0.1, False)], (0.2, 0.2, 0.7, 0.8))
    assert mask.grid == (SIDE * 4, SIDE * 4)


def test_find_matches_the_official_processor(models: tuple[Any, Any, Any]) -> None:
    official, ours, image = models
    processor = transformers.Sam3Processor(
        transformers.Sam3ImageProcessor(size={"height": SIZE, "width": SIZE}),
        sam_models._clip_tokenizer(),
    )
    boxes = [[0.1, 0.1, 0.3, 0.3], [0.5, 0.5, 0.6, 0.6]]
    inputs = processor(
        images=image,
        input_boxes=[[[v * SIZE for v in box] for box in boxes]],
        input_boxes_labels=[[1, 0]],
        return_tensors="pt",
    )
    with torch.inference_mode():
        out = official.detector_model(
            pixel_values=inputs.pixel_values,
            input_ids=inputs.input_ids,
            attention_mask=inputs.attention_mask,
            input_boxes=inputs.input_boxes,
            input_boxes_labels=inputs.input_boxes_labels,
        )
    (expected,) = processor.post_process_instance_segmentation(out, threshold=0.0)
    found = ours.find(ours.encode(image), [tuple(boxes[0])], [tuple(boxes[1])], None, 0.0)
    scores = sorted((float(s) for s in expected["scores"]), reverse=True)
    assert [m.score for m in found] == pytest.approx(scores, abs=1e-5)


def test_find_by_words_matches_the_official_processor(models: tuple[Any, Any, Any]) -> None:
    """自动标只给英文词，不给框。"""
    official, ours, image = models
    processor = transformers.Sam3Processor(
        transformers.Sam3ImageProcessor(size={"height": SIZE, "width": SIZE}),
        sam_models._clip_tokenizer(),
    )
    features = ours.encode(image)
    for words in ("screw hole", "scratch"):
        inputs = processor(images=image, text=words, return_tensors="pt")
        with torch.inference_mode():
            out = official.detector_model(
                pixel_values=inputs.pixel_values,
                input_ids=inputs.input_ids,
                attention_mask=inputs.attention_mask,
            )
        (expected,) = processor.post_process_instance_segmentation(out, threshold=0.0)
        scores = sorted((float(s) for s in expected["scores"]), reverse=True)
        found = ours.find(features, [], [], words, 0.0)
        assert [m.score for m in found] == pytest.approx(scores, abs=1e-5)


def test_weights_of_another_model(models: tuple[Any, Any, Any]) -> None:
    with pytest.raises(sam_models.BadWeightsError):
        sam_models.Sam2("sam2.1-tiny", {"a": torch.zeros(1)}, "cpu")


def test_tokenizer_matches_clip() -> None:
    tokens = sam_models._clip_tokenizer()("a photo of a cat")["input_ids"]
    assert tokens == [49406, 320, 1125, 539, 320, 2368, 49407]
