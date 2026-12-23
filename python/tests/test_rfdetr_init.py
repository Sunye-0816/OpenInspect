# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""oi_tools.rfdetr_init 的测试：核对权重文件、重采样 DINOv2 参数（重采样的测试要装 torch 才跑）。"""
from __future__ import annotations

import hashlib
from pathlib import Path

import pytest

from oi_tools import rfdetr_init as init

PREFIX = "backbone.0.encoder.encoder."


def test_local_backbone_is_verified(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    path = tmp_path / "权重.safetensors"
    with pytest.raises(FileNotFoundError, match="backbone weights not found"):
        init.fetch_backbone(path)
    path.write_bytes(b"not the real file")
    with pytest.raises(ValueError, match="expected SHA256"):
        init.fetch_backbone(path)
    monkeypatch.setattr(init, "DINOV2_SHA256", hashlib.sha256(b"not the real file").hexdigest())
    assert init.fetch_backbone(path) == path


def test_official_weights_are_rejected(tmp_path: Path) -> None:
    checkpoint = tmp_path / "renamed.pth"
    checkpoint.write_bytes(b"weights")
    md5 = hashlib.md5(b"weights").hexdigest()
    init.reject_official_weights(checkpoint, {"0" * 32: "other.pth"})
    with pytest.raises(ValueError, match="official RF-DETR weight file rf-detr-nano.pth"):
        init.reject_official_weights(checkpoint, {md5: "rf-detr-nano.pth"})


def test_patch_kernel_keeps_responses() -> None:
    """放大后的图块经过新卷积核，输出和原图块经过原卷积核一样。"""
    torch = pytest.importorskip("torch")
    generator = torch.Generator().manual_seed(0)
    kernel = torch.randn(5, 3, 14, 14, generator=generator)
    patch = torch.randn(1, 3, 14, 14, generator=generator)
    larger = torch.nn.functional.interpolate(
        patch, size=(16, 16), mode="bicubic", align_corners=False, antialias=True
    )
    new = init.resample_patch_kernel(kernel, 16)
    assert new.shape == (5, 3, 16, 16) and new.dtype == kernel.dtype
    expected, actual = (kernel * patch).sum((1, 2, 3)), (new * larger).sum((1, 2, 3))
    assert torch.allclose(expected, actual, atol=1e-3)
    assert init.resample_patch_kernel(kernel, 12).shape == (5, 3, 12, 12)
    assert torch.equal(init.resample_patch_kernel(kernel, 14), kernel)


def test_positions_keep_class_token_and_layout() -> None:
    torch = pytest.importorskip("torch")
    # 每格的值等于列号：缩小以后仍要从左到右增大、上下相同。
    columns = torch.arange(37.0).repeat(37).reshape(1, -1, 1)
    positions = torch.cat([torch.full((1, 1, 1), -7.0), columns], dim=1)
    result = init.resample_positions(positions, 24)
    assert result.shape == (1, 1 + 24 * 24, 1)
    assert result[0, 0, 0] == -7.0
    grid = result[0, 1:, 0].reshape(24, 24)
    assert torch.allclose(grid, grid[:1].expand(24, -1), atol=1e-4)
    assert (grid[0, 1:] > grid[0, :-1]).all()
    with pytest.raises(ValueError, match="not a square grid"):
        init.resample_positions(positions[:, :-1], 24)


def test_merge_backbone_requires_matching_parameters() -> None:
    torch = pytest.importorskip("torch")
    patch, position = init._PATCH_KEY, init._POSITION_KEY
    model = {
        PREFIX + patch: torch.zeros(4, 3, 16, 16),
        PREFIX + position: torch.zeros(1, 1 + 4, 4),
        PREFIX + "layernorm.weight": torch.zeros(4),
        "class_embed.weight": torch.full((2,), 3.0),
    }
    backbone = {
        patch: torch.ones(4, 3, 14, 14),
        position: torch.ones(1, 1 + 9, 4),
        "layernorm.weight": torch.ones(4),
    }
    merged = init.merge_backbone(model, backbone)
    assert {k: v.shape for k, v in merged.items()} == {k: v.shape for k, v in model.items()}
    assert torch.equal(merged[PREFIX + "layernorm.weight"], torch.ones(4))
    assert torch.equal(merged["class_embed.weight"], model["class_embed.weight"])

    with pytest.raises(RuntimeError, match="backbone parameters differ"):
        init.merge_backbone(model, {k: v for k, v in backbone.items() if k != patch})
    with pytest.raises(RuntimeError, match="shape mismatch for"):
        init.merge_backbone(model, {**backbone, "layernorm.weight": torch.ones(5)})
