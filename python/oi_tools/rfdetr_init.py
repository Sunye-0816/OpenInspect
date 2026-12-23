# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""准备 RF-DETR 训练用的初始权重：DINOv2 ViT-S/14 骨干（Apache-2.0）加随机的检测头。

rfdetr 的检测（patch 16）、分割（patch 12）尺寸自己不会加载 DINOv2（patch 14、37 × 37 格位置编码），
不给官方权重时骨干从随机参数开始。这里把 patch 嵌入的卷积核和位置编码重采样到目标尺寸，和随机的
检测头一起存成 rfdetr 能读的检查点。官方权重不能用来初始化要发布的模型（原因见
third_party/dependencies.json），认出来就报错。
"""
from __future__ import annotations

import contextlib
import hashlib
import logging
import warnings
from collections.abc import Iterator, Mapping
from pathlib import Path
from typing import Any

DINOV2_REPO = "facebook/dinov2-small"
DINOV2_REVISION = "ed25f3a31f01632728cabb09d1542f84ab7b0056"
DINOV2_FILE = "model.safetensors"
DINOV2_SHA256 = "ae1e99fcefd534ed978cdeb8326f08030c96e28b7a81ffcbc98a857c84d14be1"

_BACKBONE_PREFIX = "backbone.0.encoder.encoder."
_PATCH_KEY = "embeddings.patch_embeddings.projection.weight"
_POSITION_KEY = "embeddings.position_embeddings"


def file_digest(path: Path, algorithm: str) -> str:
    digest = hashlib.new(algorithm)
    with path.open("rb") as f:
        while chunk := f.read(1 << 20):
            digest.update(chunk)
    return digest.hexdigest()


def fetch_backbone(local_file: Path | None = None) -> Path:
    """返回 dinov2-small 的权重文件：用给定的，或从 Hugging Face 下载固定版本；都核对 SHA256。"""
    if local_file is not None:
        if not local_file.is_file():
            raise FileNotFoundError(f"backbone weights not found: {local_file}")
        path = local_file
    else:
        from huggingface_hub import hf_hub_download

        try:
            path = Path(hf_hub_download(DINOV2_REPO, DINOV2_FILE, revision=DINOV2_REVISION))
        except Exception as exc:
            raise RuntimeError(
                f"cannot download {DINOV2_REPO}/{DINOV2_FILE} from Hugging Face ({exc}); download "
                "the file on another machine and pass it with --backbone-weights"
            ) from exc
    actual = file_digest(path, "sha256")
    if actual != DINOV2_SHA256:
        raise ValueError(
            f"{path} is not {DINOV2_REPO}/{DINOV2_FILE}: "
            f"expected SHA256 {DINOV2_SHA256}, got {actual}"
        )
    return path


def reject_official_weights(checkpoint: Path, official_md5: Mapping[str, str]) -> None:
    """检查点是 RF-DETR 官方权重时报错。official_md5 是 MD5 到文件名的映射。"""
    name = official_md5.get(file_digest(checkpoint, "md5"))
    if name is not None:
        raise ValueError(
            f"{checkpoint} is the official RF-DETR weight file {name}, which OpenInspect does not "
            "use to initialize models (pre-training data limited to academic use); "
            "use --init dinov2 or a checkpoint you trained yourself"
        )


def official_weight_md5() -> dict[str, str]:
    """rfdetr 登记的全部官方权重：MD5 到文件名。"""
    from rfdetr.assets.model_weights import ModelWeights

    return {w.md5_hash: w.filename for w in ModelWeights if w.md5_hash}


def resample_patch_kernel(kernel: Any, size: int) -> Any:
    """把 patch 嵌入的卷积核 [C, 3, P, P] 换成 size × size（FlexiViT 的伪逆法，arXiv 2212.08013）。

    图块放大到新尺寸后，和新卷积核的内积等于原图块和原卷积核的内积；直接插值卷积核做不到这一点。
    """
    import torch
    import torch.nn.functional as F

    old = kernel.shape[-1]
    if old == size:
        return kernel.clone()
    basis = torch.eye(old * old, dtype=torch.float64).reshape(-1, 1, old, old)
    resized = F.interpolate(
        basis, size=(size, size), mode="bicubic", align_corners=False, antialias=True
    ).reshape(old * old, size * size)
    flat = kernel.to(torch.float64).reshape(-1, old * old)
    new = flat @ torch.linalg.pinv(resized).T
    return new.reshape(*kernel.shape[:2], size, size).to(kernel.dtype)


def resample_positions(positions: Any, grid: int) -> Any:
    """把位置编码 [1, 1 + N², D] 双三次插值到 grid × grid 格，类别标记不变。"""
    import torch
    import torch.nn.functional as F

    old = round((positions.shape[1] - 1) ** 0.5)
    if old * old != positions.shape[1] - 1:
        raise ValueError(f"position embeddings are not a square grid: {tuple(positions.shape)}")
    if old == grid:
        return positions.clone()
    patches = positions[:, 1:].reshape(1, old, old, -1).permute(0, 3, 1, 2)
    patches = F.interpolate(
        patches, size=(grid, grid), mode="bicubic", align_corners=False, antialias=True
    )
    patches = patches.permute(0, 2, 3, 1).reshape(1, grid * grid, -1)
    return torch.cat([positions[:, :1], patches], dim=1)


def merge_backbone(model_state: Mapping[str, Any], backbone: Mapping[str, Any]) -> dict[str, Any]:
    """把 DINOv2 的参数装进 RF-DETR 的 state_dict；骨干参数必须一个不多、一个不少、形状一致。"""
    expected = {k for k in model_state if k.startswith(_BACKBONE_PREFIX)}
    renamed = {_BACKBONE_PREFIX + k: v for k, v in backbone.items()}
    if set(renamed) != expected:
        different = sorted(set(renamed) ^ expected)
        raise RuntimeError(
            f"DINOv2 and RF-DETR backbone parameters differ ({len(different)}): "
            + ", ".join(different[:5])
        )
    patch_key, position_key = _BACKBONE_PREFIX + _PATCH_KEY, _BACKBONE_PREFIX + _POSITION_KEY
    renamed[patch_key] = resample_patch_kernel(
        renamed[patch_key], model_state[patch_key].shape[-1]
    )
    grid = round((model_state[position_key].shape[1] - 1) ** 0.5)
    renamed[position_key] = resample_positions(renamed[position_key], grid)
    for key, value in renamed.items():
        if value.shape != model_state[key].shape:
            raise RuntimeError(
                f"shape mismatch for {key}: DINOv2 {tuple(value.shape)}, "
                f"RF-DETR {tuple(model_state[key].shape)}"
            )
    return {**model_state, **renamed}


@contextlib.contextmanager
def _quiet_rfdetr() -> Iterator[None]:
    """建随机模型时 rfdetr 会警告“骨干从随机参数开始”；马上就要装 DINOv2，这条警告只会误导人。"""
    logger = logging.getLogger("rf-detr")
    level = logger.level
    logger.setLevel(logging.ERROR)
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("ignore")
            yield
    finally:
        logger.setLevel(level)


def write_dinov2_checkpoint(
    model_class: Any, num_classes: int, backbone_file: Path, out_path: Path
) -> None:
    """建一个随机的 RF-DETR，装进 DINOv2 骨干，存成 pretrain_weights 能读的检查点。

    要存成文件再传，因为 RFDETR.train() 会重新建模型，内存里改过的参数不会带过去。
    """
    import torch
    from safetensors.torch import load_file

    with _quiet_rfdetr():
        model = model_class(pretrain_weights=None, num_classes=num_classes, device="cpu")
    config = model.model_config
    state = merge_backbone(model.model.model.state_dict(), load_file(str(backbone_file)))
    torch.save(
        {
            "model": state,
            "args": {"num_queries": config.num_queries, "group_detr": config.group_detr},
        },
        out_path,
    )
