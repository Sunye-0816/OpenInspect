# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""使用 anomalib 2.9 的 Dinomaly 只用良品图训练缺陷检测模型并导出为 model.onnx 与 model.json。

anomalib / torch / torchvision / onnx / numpy / cv2 均在函数内部按需导入，未安装时仍可导入
本模块并运行全部纯函数单元测试。预处理纯函数与 docs/ARCHITECTURE.md“模型元数据 model.json”
以及 C++ 算子的规则逐条一致。
"""
from __future__ import annotations

import argparse
import json
import math
import random
import shutil
import sys
import tempfile
import time
from collections.abc import Iterator, Sequence
from contextlib import contextmanager
from functools import partial
from importlib import metadata as importlib_metadata
from pathlib import Path
from typing import Any

from oi_tools.export_rfdetr import TensorSpec
from oi_tools.export_rfdetr import _inspect_exported_onnx as _rfdetr_inspect_exported_onnx
from oi_tools.model_meta import SCHEMA_VERSION, ModelMeta

# 支持的 DINOv2 带寄存器编码器：(anomalib/timm 编码器名, Hugging Face 模型卡 ID)。
ENCODERS: dict[str, tuple[str, str]] = {
    "small": ("vit_small_patch14_reg4_dinov2", "timm/vit_small_patch14_reg4_dinov2.lvd142m"),
    "base": ("vit_base_patch14_reg4_dinov2", "timm/vit_base_patch14_reg4_dinov2.lvd142m"),
    "large": ("vit_large_patch14_reg4_dinov2", "timm/vit_large_patch14_reg4_dinov2.lvd142m"),
}

SUPPORTED_IMAGE_EXTENSIONS: frozenset[str] = frozenset(
    {".png", ".jpg", ".jpeg", ".bmp", ".pgm", ".ppm"}
)

DEVICES: tuple[str, ...] = ("auto", "cpu", "mps", "cuda")
SIZE_MULTIPLE = 14
MIN_SIZE = 112
MAX_SIZE = 1008
DEFAULT_SIZE = 392
MIN_GOOD_IMAGES = 10
MIN_OPSET = 17
EXPORT_OPSET_CANDIDATES: tuple[int, ...] = (17, 18)
MAX_CACHE_BYTES = 2 * 1024 * 1024 * 1024  # 训练+验证集缓存总字节上限（2 GiB）
MIN_SUGGESTED_THRESHOLD = 1e-6
LOSS_POINTS = 200  # 损失曲线大约画这么多个点

IMAGENET_MEAN: tuple[float, float, float] = (0.485, 0.456, 0.406)
IMAGENET_STD: tuple[float, float, float] = (0.229, 0.224, 0.225)


class StepHooks:
    """训练时告诉调用者做到哪了。命令行用不着，都是空的。"""

    def stage(self, name: str) -> None:
        """换了一步：prepare、train、evaluate、export。"""

    def step_finished(self, step: int, max_steps: int) -> None:
        """练完了一步（从 1 开始）。"""

    def loss(self, step: int, value: float) -> None:
        """到这一步为止一小段的平均损失，整个训练大约报 LOSS_POINTS 次。"""


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def validate_encoder(encoder: str) -> tuple[str, str]:
    """校验编码器简称，返回 (timm 编码器名, Hugging Face 模型卡 ID)。"""
    if not isinstance(encoder, str) or encoder not in ENCODERS:
        raise ValueError(
            f"unsupported encoder {encoder!r}; supported encoders: {', '.join(ENCODERS)}"
        )
    return ENCODERS[encoder]


def validate_size(size: int) -> int:
    """校验正方形输入边长：必须是 14 的倍数且在 [112, 1008] 内。"""
    if not _is_int(size) or size < MIN_SIZE or size > MAX_SIZE or size % SIZE_MULTIPLE != 0:
        raise ValueError(
            f"size must be a multiple of {SIZE_MULTIPLE} in [{MIN_SIZE}, {MAX_SIZE}], got {size!r}"
        )
    return size


def validate_train_params(
    *, encoder: str, size: int, max_steps: int, batch_size: int, val_ratio: float, device: str
) -> None:
    """校验训练参数取值范围。"""
    validate_encoder(encoder)
    validate_size(size)
    if not _is_int(max_steps) or max_steps <= 0:
        raise ValueError(f"max_steps must be a positive integer, got {max_steps!r}")
    if not _is_int(batch_size) or batch_size <= 0:
        raise ValueError(f"batch_size must be a positive integer, got {batch_size!r}")
    if (
        isinstance(val_ratio, bool)
        or not isinstance(val_ratio, (int, float))
        or not math.isfinite(val_ratio)
        or not 0.0 < float(val_ratio) < 1.0
    ):
        raise ValueError(f"val_ratio must be a finite number in (0, 1), got {val_ratio!r}")
    if device not in DEVICES:
        raise ValueError(f"unsupported device {device!r}; expected one of {DEVICES}")


def list_images(directory: Path) -> list[Path]:
    """非递归列出目录下受支持的图片文件（扩展名不分大小写），按文件名升序排列。"""
    if not directory.exists():
        raise FileNotFoundError(f"image directory not found: {directory}")
    if not directory.is_dir():
        raise ValueError(f"image path is not a directory: {directory}")
    images = sorted(
        (
            p
            for p in directory.iterdir()
            if p.is_file() and p.suffix.lower() in SUPPORTED_IMAGE_EXTENSIONS
        ),
        key=lambda p: p.name,
    )
    if not images:
        exts = ", ".join(sorted(SUPPORTED_IMAGE_EXTENSIONS))
        raise ValueError(
            f"no supported image files found in directory {directory} (supported: {exts})"
        )
    return images


def list_good_and_defect_images(
    good_dir: Path, defect_dir: Path | None = None
) -> tuple[list[Path], list[Path]]:
    """读取并校验良品目录（至少 10 张）及可选的缺陷目录（若提供至少 1 张）。"""
    good_images = list_images(good_dir)
    if len(good_images) < MIN_GOOD_IMAGES:
        raise ValueError(
            f"good directory {good_dir} has only {len(good_images)} image(s); "
            f"at least {MIN_GOOD_IMAGES} good images are required"
        )
    defect_images = list_images(defect_dir) if defect_dir is not None else []
    return good_images, defect_images


def split_good_images(
    good_images: Sequence[Path], val_ratio: float, seed: int
) -> tuple[list[Path], list[Path]]:
    """按固定随机种子将良品图划分为训练集和验证集，保证两边至少各 1 张并按文件名排序。"""
    n = len(good_images)
    if n < MIN_GOOD_IMAGES:
        raise ValueError(f"at least {MIN_GOOD_IMAGES} good images are required, got {n}")
    if (
        isinstance(val_ratio, bool)
        or not isinstance(val_ratio, (int, float))
        or not math.isfinite(val_ratio)
        or not 0.0 < float(val_ratio) < 1.0
    ):
        raise ValueError(f"val_ratio must be a finite number in (0, 1), got {val_ratio!r}")

    shuffled = list(good_images)
    random.Random(seed).shuffle(shuffled)
    val_count = max(1, min(n - 1, round(n * float(val_ratio))))
    return (
        sorted(shuffled[val_count:], key=lambda p: p.name),
        sorted(shuffled[:val_count], key=lambda p: p.name),
    )


def _to_unit_float(value: int | float, depth: str) -> float:
    if isinstance(value, bool):
        raise ValueError(f"pixel value must be numeric, got {value!r}")
    if depth == "u8":
        iv = int(value)
        if not 0 <= iv <= 255:
            raise ValueError(f"u8 pixel value out of range [0, 255]: {value!r}")
        return iv / 255.0
    if depth == "u16":
        iv = int(value)
        if not 0 <= iv <= 65535:
            raise ValueError(f"u16 pixel value out of range [0, 65535]: {value!r}")
        return (iv // 257) / 255.0  # 与 C++ 及 ARCHITECTURE 一致：先整除 257 再除以 255
    if depth == "f32":
        fv = float(value)
        if not math.isfinite(fv):
            raise ValueError(f"f32 pixel value must be finite: {value!r}")
        return fv
    raise ValueError(f"unsupported pixel depth {depth!r}; expected 'u8', 'u16', or 'f32'")


def _bilinear_weights(src_len: int, dst_len: int) -> list[tuple[int, int, float]]:
    """计算像素中心对齐（align_corners=False）的双线性插值采样索引与权重。"""
    scale = src_len / dst_len
    max_idx = src_len - 1
    table: list[tuple[int, int, float]] = []
    for i in range(dst_len):
        pos = (i + 0.5) * scale - 0.5
        if pos <= 0.0:
            table.append((0, 0, 0.0))
        elif pos >= max_idx:
            table.append((max_idx, max_idx, 0.0))
        else:
            lo = math.floor(pos)
            table.append((lo, lo + 1, pos - lo))
    return table


def preprocess_pixels(
    pixels: Sequence[Any],
    target_width: int,
    target_height: int | None = None,
    *,
    depth: str = "u8",
    color_order: str = "rgb",
) -> list[list[list[float]]]:
    """按 model.json 预处理约定把图像像素换算成 CHW RGB 浮点列表（纯 Python，无第三方依赖）。

    规则与 docs/ARCHITECTURE.md“模型元数据 model.json”及 C++ 端完全一致：
      1. U8 除以 255；U16 先整除 257 再除以 255；F32 视为已在 0~1；
      2. 1 通道复制成 3 通道；4 通道去掉第 4 通道；按 color_order（rgb 或 bgr）排成 RGB；
      3. 先转浮点再双线性拉伸到 target_height x target_width（像素中心对齐、不抗锯齿）。
    """
    dst_w = target_width
    dst_h = target_width if target_height is None else target_height
    if not _is_int(dst_w) or dst_w <= 0 or not _is_int(dst_h) or dst_h <= 0:
        raise ValueError(f"target size must be positive integers, got ({dst_w!r}, {dst_h!r})")
    if color_order not in ("rgb", "bgr"):
        raise ValueError(f"color_order must be 'rgb' or 'bgr', got {color_order!r}")
    if depth not in ("u8", "u16", "f32"):
        raise ValueError(f"unsupported pixel depth {depth!r}; expected 'u8', 'u16', or 'f32'")

    src_h = len(pixels)
    if src_h == 0 or len(pixels[0]) == 0:
        raise ValueError("input image height and width must be positive")
    src_w = len(pixels[0])
    sample_px = pixels[0][0]
    is_scalar = isinstance(sample_px, (int, float)) and not isinstance(sample_px, bool)
    src_c = 1 if is_scalar else len(sample_px)
    if src_c not in (1, 3, 4):
        raise ValueError(f"unsupported channel count {src_c}; expected 1, 3, or 4")

    planes: list[list[list[float]]] = [[[0.0] * src_w for _ in range(src_h)] for _ in range(3)]
    for y, row in enumerate(pixels):
        if len(row) != src_w:
            raise ValueError(f"inconsistent image row width at y={y}: {len(row)} != {src_w}")
        for x, px in enumerate(row):
            if is_scalar or src_c == 1:
                if not is_scalar and len(px) != 1:
                    raise ValueError(f"inconsistent channel count at ({x}, {y})")
                v = _to_unit_float(px if is_scalar else px[0], depth)
                planes[0][y][x] = planes[1][y][x] = planes[2][y][x] = v
            else:
                if len(px) != src_c:
                    raise ValueError(f"inconsistent channel count at ({x}, {y})")
                c0 = _to_unit_float(px[0], depth)
                c1 = _to_unit_float(px[1], depth)
                c2 = _to_unit_float(px[2], depth)
                if color_order == "bgr":
                    planes[0][y][x], planes[1][y][x], planes[2][y][x] = c2, c1, c0
                else:
                    planes[0][y][x], planes[1][y][x], planes[2][y][x] = c0, c1, c2

    if src_h == dst_h and src_w == dst_w:
        return planes

    yw = _bilinear_weights(src_h, dst_h)
    xw = _bilinear_weights(src_w, dst_w)
    return [
        [
            [
                (1.0 - fy) * ((1.0 - fx) * plane[y0][x0] + fx * plane[y0][x1])
                + fy * ((1.0 - fx) * plane[y1][x0] + fx * plane[y1][x1])
                for x0, x1, fx in xw
            ]
            for y0, y1, fy in yw
        ]
        for plane in planes
    ]


def preprocess_image_tensor(array: Any, size: int, *, color_order: str = "bgr") -> Any:
    """向量化预处理 NumPy 图像为 float32 CHW RGB 张量 [3, size, size]（值域 0~1）。"""
    import numpy as np
    import torch
    import torch.nn.functional as F

    if not _is_int(size) or size <= 0:
        raise ValueError(f"size must be a positive integer, got {size!r}")
    if color_order not in ("rgb", "bgr"):
        raise ValueError(f"color_order must be 'rgb' or 'bgr', got {color_order!r}")

    arr = np.asarray(array)
    if arr.ndim == 2:
        h, w, channels = arr.shape[0], arr.shape[1], 1
    elif arr.ndim == 3:
        h, w, channels = arr.shape
    else:
        raise ValueError(f"expected 2D or 3D image array, got shape {arr.shape}")
    if h <= 0 or w <= 0:
        raise ValueError(f"image dimensions must be positive, got shape {arr.shape}")
    if channels not in (1, 3, 4):
        raise ValueError(f"unsupported channel count {channels}; expected 1, 3, or 4")

    if arr.dtype == np.uint8:
        img_f = arr.astype(np.float32) / np.float32(255.0)
    elif arr.dtype == np.uint16:
        img_f = (arr // np.uint16(257)).astype(np.float32) / np.float32(255.0)
    elif arr.dtype == np.float32:
        img_f = arr.astype(np.float32, copy=False)
    else:
        raise ValueError(f"unsupported image dtype {arr.dtype}; expected uint8, uint16, or float32")

    if img_f.ndim == 2:
        rgb = np.repeat(img_f[:, :, None], 3, axis=2)
    elif channels == 1:
        rgb = np.repeat(img_f, 3, axis=2)
    else:
        three = img_f[:, :, :3]
        rgb = three[:, :, ::-1] if color_order == "bgr" else three

    tensor = torch.from_numpy(np.ascontiguousarray(rgb.transpose(2, 0, 1), dtype=np.float32))
    if h != size or w != size:
        # 用 float64 做双线性插值再转回 float32，避免单精度坐标舍入
        # （与 OpenCV 双精度坐标及纯函数参考实现一致）。
        tensor = (
            F.interpolate(
                tensor.unsqueeze(0).to(torch.float64),
                size=(size, size),
                mode="bilinear",
                align_corners=False,
                antialias=False,
            )
            .squeeze(0)
            .to(torch.float32)
        )
    return tensor.contiguous()


def load_and_preprocess_image(path: Path, size: int) -> Any:
    """按 UTF-8 路径读图（支持中文路径、U8/U16 与 1/3/4 通道）并预处理为 [3, size, size] 张量。"""
    import cv2
    import numpy as np

    raw = path.read_bytes()
    if not raw:
        raise ValueError(f"image file is empty: {path}")
    # 与 apps/oi_cli/image_io.cpp 一致使用 IMREAD_ANYDEPTH | IMREAD_ANYCOLOR，
    # 保证带 EXIF 方向标记的 JPEG 在训练与 oi_cli 检测时朝向一致，同时保留 8/16 位深度。
    arr = cv2.imdecode(
        np.frombuffer(raw, dtype=np.uint8), cv2.IMREAD_ANYDEPTH | cv2.IMREAD_ANYCOLOR
    )
    if arr is None or arr.size == 0:
        raise ValueError(f"failed to decode image file: {path}")
    return preprocess_image_tensor(arr, size, color_order="bgr")


def _is_valid_batch_dim(dim: int | str | None) -> bool:
    if isinstance(dim, bool):
        return False
    if dim is None:
        return True
    if isinstance(dim, str):
        return len(dim) > 0
    return isinstance(dim, int) and dim in (1, -1)


def _is_static_dim(dim: int | str | None, expected: int) -> bool:
    return isinstance(dim, int) and not isinstance(dim, bool) and dim == expected


def validate_onnx_io(
    inputs: Sequence[TensorSpec],
    outputs: Sequence[TensorSpec],
    expected_size: int,
    default_opset: int,
) -> None:
    """检查导出的 Dinomaly ONNX 模型默认 opset 与输入输出张量规格（不跑推理）。"""
    validate_size(expected_size)
    if not _is_int(default_opset) or default_opset < MIN_OPSET:
        raise ValueError(f"expected default ONNX opset >= {MIN_OPSET}, got {default_opset!r}")
    if len(inputs) != 1:
        raise ValueError(f"expected exactly 1 input ('input'), got {len(inputs)}")

    inp = inputs[0]
    if inp.name != "input":
        raise ValueError(f"expected input name 'input', got {inp.name!r}")
    if inp.dtype != "float32":
        raise ValueError(f"input 'input' must be float32, got {inp.dtype!r}")
    if (
        len(inp.shape) != 4
        or not _is_valid_batch_dim(inp.shape[0])
        or not _is_static_dim(inp.shape[1], 3)
        or not _is_static_dim(inp.shape[2], expected_size)
        or not _is_static_dim(inp.shape[3], expected_size)
    ):
        raise ValueError(
            f"input 'input' shape mismatch: expected [1 or dynamic, 3, {expected_size}, "
            f"{expected_size}], got {list(inp.shape)}"
        )

    by_name: dict[str, TensorSpec] = {}
    for spec in outputs:
        if spec.name in by_name:
            raise ValueError(f"duplicate output tensor name: {spec.name!r}")
        by_name[spec.name] = spec

    missing = [n for n in ("pred_score", "anomaly_map") if n not in by_name]
    if missing:
        raise ValueError(
            f"missing required output(s) {missing}; model outputs: {[o.name for o in outputs]}"
        )

    score_spec = by_name["pred_score"]
    if score_spec.dtype != "float32":
        raise ValueError(f"output 'pred_score' must be float32, got {score_spec.dtype!r}")
    if len(score_spec.shape) != 1 or not _is_valid_batch_dim(score_spec.shape[0]):
        raise ValueError(
            f"output 'pred_score' shape mismatch: expected 1D [1 or dynamic], "
            f"got {list(score_spec.shape)}"
        )

    map_spec = by_name["anomaly_map"]
    if map_spec.dtype != "float32":
        raise ValueError(f"output 'anomaly_map' must be float32, got {map_spec.dtype!r}")
    if (
        len(map_spec.shape) != 4
        or not _is_valid_batch_dim(map_spec.shape[0])
        or not _is_static_dim(map_spec.shape[1], 1)
        or not _is_static_dim(map_spec.shape[2], expected_size)
        or not _is_static_dim(map_spec.shape[3], expected_size)
    ):
        raise ValueError(
            f"output 'anomaly_map' shape mismatch: expected [1 or dynamic, 1, {expected_size}, "
            f"{expected_size}], got {list(map_spec.shape)}"
        )


def build_source_description(
    *, encoder: str, anomalib_version: str, data_label: str, custom_source: str = ""
) -> str:
    """生成写入 model.json 的 source 字段。"""
    if custom_source.strip():
        return custom_source.strip()
    _, hf_repo = validate_encoder(encoder)
    label = data_label.strip() or "custom"
    return (
        f"anomalib {anomalib_version} Dinomaly; "
        f"encoder {hf_repo} (Apache-2.0); trained on {label}"
    )


def build_model_meta(
    *,
    encoder: str,
    size: int,
    onnx_opset: int,
    data_label: str,
    anomalib_version: str = "unknown",
    name: str | None = None,
    license_expr: str = "Apache-2.0",
    source: str = "",
) -> ModelMeta:
    """构造并校验 Dinomaly 的 ModelMeta（mean 全 0、std 全 1，ImageNet 归一化在图内）。"""
    validate_encoder(encoder)
    validate_size(size)
    label = data_label.strip()
    resolved_name = (
        name.strip()
        if (name is not None and name.strip())
        else (f"dinomaly-{encoder}-{label}" if label else f"dinomaly-{encoder}")
    )
    meta = ModelMeta(
        name=resolved_name,
        task="anomaly",
        architecture=f"dinomaly-{encoder}",
        license=license_expr,
        input_width=size,
        input_height=size,
        input_channels=3,
        source=build_source_description(
            encoder=encoder,
            anomalib_version=anomalib_version,
            data_label=label,
            custom_source=source,
        ),
        color="rgb",
        resize="stretch",
        mean=[0.0, 0.0, 0.0],
        std=[1.0, 1.0, 1.0],
        classes=[],
        max_detections=0,
        onnx_opset=onnx_opset,
        schema_version=SCHEMA_VERSION,
    )
    meta.validate()
    return meta


def compute_image_metrics(
    labels: Sequence[int], scores: Sequence[float], *, threshold: float = 0.5
) -> dict[str, float | int]:
    """用纯 Python 计算图像级 AUROC（含并列分处理）及严格 > threshold 下的 F1、漏检与误报数。"""
    if len(labels) != len(scores) or not labels:
        raise ValueError("labels and scores must be non-empty sequences of equal length")
    pos = [float(s) for y, s in zip(labels, scores, strict=True) if y == 1]
    neg = [float(s) for y, s in zip(labels, scores, strict=True) if y == 0]
    if not pos or not neg:
        raise ValueError("both good (0) and defect (1) samples are required to compute AUROC/F1")

    wins = sum(1.0 if p > n else (0.5 if p == n else 0.0) for p in pos for n in neg)
    auroc = wins / (len(pos) * len(neg))
    tp = sum(1 for p in pos if p > threshold)
    fn = len(pos) - tp
    fp = sum(1 for n in neg if n > threshold)
    denom = 2 * tp + fp + fn
    return {
        "image_auroc": auroc,
        "image_f1": (2.0 * tp / denom) if denom > 0 else 0.0,
        "false_negatives": fn,
        "false_positives": fp,
    }


def compute_suggested_threshold(
    *,
    good_raw_scores: Sequence[float],
    defect_raw_scores: Sequence[float],
    image_threshold: float | None,
    image_min: float | None,
    image_max: float | None,
) -> float | None:
    """在良品与缺陷原始分可分开时，取两者间隔中点换算为归一化建议阈值，裁到 (0, 1]。

    anomalib 的 F1AdaptiveThreshold 常把阈值定在最低分缺陷图本身（归一化后正好 0.5），
    严格 > 0.5 时会漏掉该样本。取良品最高原始分与缺陷最低原始分的中点可留出对称裕量；
    若两类原始分有重叠或归一化参数无效，返回 None。
    """
    if not good_raw_scores or not defect_raw_scores:
        return None
    if image_threshold is None or image_min is None or image_max is None:
        return None
    if not (
        math.isfinite(image_threshold) and math.isfinite(image_min) and math.isfinite(image_max)
    ):
        return None
    span = image_max - image_min
    if span <= 0.0:
        return None

    good_max = max(float(s) for s in good_raw_scores)
    defect_min = min(float(s) for s in defect_raw_scores)
    if not (math.isfinite(good_max) and math.isfinite(defect_min)) or good_max >= defect_min:
        return None

    raw_mid = 0.5 * (good_max + defect_min)
    normalized = (raw_mid - image_threshold) / span + 0.5
    return min(1.0, max(MIN_SUGGESTED_THRESHOLD, normalized))


def dataset_cache_capacity(size: int, max_cache_bytes: int = MAX_CACHE_BYTES) -> int:
    """按字节上限计算训练与验证集总计最多可常驻内存的 float32 [3, size, size] 图像张数。"""
    validate_size(size)
    if not _is_int(max_cache_bytes) or max_cache_bytes < 0:
        raise ValueError(f"max_cache_bytes must be a non-negative integer, got {max_cache_bytes!r}")
    bytes_per_image = 3 * size * size * 4
    return max_cache_bytes // bytes_per_image


def check_output_dir(out_dir: Path) -> None:
    """确保输出目录未包含已有产物文件，避免意外覆盖。"""
    if out_dir.exists() and not out_dir.is_dir():
        raise FileExistsError(f"output path exists and is not a directory: {out_dir}")
    for filename in ("model.onnx", "model.json", "train_report.json"):
        target = out_dir / filename
        if target.exists():
            raise FileExistsError(f"refusing to overwrite existing file: {target}")


def _inspect_exported_onnx(onnx_path: Path) -> tuple[list[TensorSpec], list[TensorSpec], int]:
    return _rfdetr_inspect_exported_onnx(onnx_path)


def _package_version(dist_name: str, module_name: str | None = None) -> str:
    try:
        return importlib_metadata.version(dist_name)
    except importlib_metadata.PackageNotFoundError:
        if module_name:
            try:
                return str(getattr(__import__(module_name), "__version__", "unknown"))
            except ModuleNotFoundError:
                return "unknown"
        return "unknown"


def _resolve_device(device: str) -> str:
    import torch

    has_mps = hasattr(torch.backends, "mps") and torch.backends.mps.is_available()
    if device == "auto":
        return "cuda" if torch.cuda.is_available() else ("mps" if has_mps else "cpu")
    if device == "cuda" and not torch.cuda.is_available():
        raise RuntimeError("CUDA requested (--device cuda) but torch.cuda.is_available() is False")
    if device == "mps" and not has_mps:
        raise RuntimeError(
            "MPS requested (--device mps) but torch.backends.mps.is_available() is False"
        )
    return device


def _finite_or_none(tensor: Any) -> float | None:
    val = float(tensor.detach().cpu().item())
    return val if math.isfinite(val) else None


def _build_datamodule(
    *,
    train_paths: Sequence[Path],
    val_good_paths: Sequence[Path],
    val_defect_paths: Sequence[Path],
    size: int,
    batch_size: int,
) -> Any:
    """构造使用统一预处理纯函数的 LightningDataModule（零 8 位量化损失）。"""
    import lightning.pytorch as pl
    import torch
    from anomalib.data.dataclasses.torch import ImageBatch, ImageItem
    from torch.utils.data import DataLoader, Dataset
    from torchvision import tv_tensors

    class _DinomalyDataset(Dataset):
        def __init__(self, samples: Sequence[tuple[Path, int]], cache_limit: int) -> None:
            self._samples = list(samples)
            cached = min(len(self._samples), max(0, cache_limit))
            self._tensors: list[Any] = [
                load_and_preprocess_image(p, size) for p, _ in self._samples[:cached]
            ]

        def __len__(self) -> int:
            return len(self._samples)

        def __getitem__(self, idx: int) -> Any:
            path, label = self._samples[idx]
            tensor = (
                self._tensors[idx]
                if idx < len(self._tensors)
                else load_and_preprocess_image(path, size)
            )
            return ImageItem(
                image=tv_tensors.Image(tensor),
                gt_label=torch.tensor(label, dtype=torch.bool),
                image_path=str(path),
            )

    # 训练集与验证集共享总字节上限（默认 2 GiB），超出的样本按需读盘，避免大分辨率下占满内存。
    total_cache_slots = dataset_cache_capacity(size)
    train_cache_slots = min(len(train_paths), total_cache_slots)
    val_cache_slots = max(0, total_cache_slots - train_cache_slots)

    train_ds = _DinomalyDataset([(p, 0) for p in train_paths], cache_limit=train_cache_slots)
    val_samples = [(p, 0) for p in val_good_paths] + [(p, 1) for p in val_defect_paths]
    val_ds = _DinomalyDataset(val_samples, cache_limit=val_cache_slots)

    class _DinomalyDataModule(pl.LightningDataModule):
        name = "dinomaly"
        category = ""

        def train_dataloader(self) -> DataLoader:
            return DataLoader(
                train_ds,
                batch_size=min(batch_size, len(train_ds)),
                shuffle=True,
                num_workers=0,
                collate_fn=ImageBatch.collate,
            )

        def val_dataloader(self) -> DataLoader:
            return DataLoader(
                val_ds,
                batch_size=min(batch_size, len(val_ds)),
                shuffle=False,
                num_workers=0,
                collate_fn=ImageBatch.collate,
            )

    return _DinomalyDataModule(), val_samples


@contextmanager
def _local_encoder_weights(weights: Path | None) -> Iterator[None]:
    """让 timm 从本机文件读编码器的权重；为 None 时照旧由 timm 从 Hugging Face 下载。

    anomalib 的 Dinomaly 不能指定权重文件，只好替它用的 timm.create_model 加上文件的位置。
    """
    if weights is None:
        yield
        return
    import timm

    original = timm.create_model
    timm.create_model = partial(original, pretrained_cfg_overlay={"file": str(weights)})
    try:
        yield
    finally:
        timm.create_model = original


def _progress_callback(hooks: StepHooks, max_steps: int) -> Any:
    import lightning.pytorch as pl

    every = max(1, max_steps // LOSS_POINTS)

    class _Progress(pl.Callback):
        def __init__(self) -> None:
            self._losses: list[Any] = []

        def on_train_batch_end(
            self, trainer: Any, pl_module: Any, outputs: Any, batch: Any, batch_idx: int
        ) -> None:
            step = trainer.global_step
            loss = outputs["loss"] if isinstance(outputs, dict) else outputs
            if loss is not None:
                self._losses.append(loss.detach())
            hooks.step_finished(step, max_steps)
            if step % every == 0 and self._losses:
                hooks.loss(step, sum(float(value) for value in self._losses) / len(self._losses))
                self._losses.clear()

    return _Progress()


def _export_dinomaly_onnx(model: Any, export_root: Path, size: int) -> tuple[Path, int]:
    """按 opset 17 导出（失败时回退 18），单文件输出（external_data=False）。"""
    last_error: Exception | None = None
    for idx, opset in enumerate(EXPORT_OPSET_CANDIDATES):
        attempt_dir = export_root / f"opset_{opset}"
        attempt_dir.mkdir(parents=True, exist_ok=True)
        try:
            onnx_path = Path(
                model.to_onnx(
                    attempt_dir,
                    model_file_name="model",
                    input_size=(size, size),
                    opset_version=opset,
                    external_data=False,
                )
            )
            return onnx_path, opset
        except Exception as exc:
            last_error = exc
            if idx + 1 < len(EXPORT_OPSET_CANDIDATES):
                next_opset = EXPORT_OPSET_CANDIDATES[idx + 1]
                print(
                    f"warning: ONNX export with opset {opset} failed ({exc}); "
                    f"retrying with opset {next_opset}",
                    file=sys.stderr,
                )
    assert last_error is not None
    raise RuntimeError(
        f"ONNX export failed for opsets {EXPORT_OPSET_CANDIDATES}: {last_error}"
    ) from last_error


def train_and_export_dinomaly(
    *, good_dir: Path, out_dir: Path, defect_dir: Path | None = None, **options: Any
) -> tuple[ModelMeta, dict[str, Any]]:
    """用一个良品目录和可选的缺陷目录训练，别的参数同 train_on_images。"""
    good_images, defect_images = list_good_and_defect_images(good_dir, defect_dir)
    return train_on_images(good_images, defect_images, out_dir, data_label=good_dir.name, **options)


def train_on_images(
    good_images: Sequence[Path],
    defect_images: Sequence[Path],
    out_dir: Path,
    *,
    data_label: str,
    encoder: str = "small",
    size: int = DEFAULT_SIZE,
    max_steps: int = 5000,
    batch_size: int = 8,
    val_ratio: float = 0.2,
    seed: int = 0,
    context_recentering: bool = False,
    name: str | None = None,
    license_expr: str = "Apache-2.0",
    source: str = "",
    device: str = "auto",
    encoder_weights: Path | None = None,
    hooks: StepHooks | None = None,
) -> tuple[ModelMeta, dict[str, Any]]:
    """训练 Dinomaly、导出 ONNX、校验结构并原子写出 model.onnx / model.json / train_report.json。

    encoder_weights 是编码器权重的本机文件（.safetensors），不给时由 timm 下载。
    """
    hooks = hooks or StepHooks()
    validate_train_params(
        encoder=encoder,
        size=size,
        max_steps=max_steps,
        batch_size=batch_size,
        val_ratio=val_ratio,
        device=device,
    )
    encoder_name, _ = validate_encoder(encoder)
    train_paths, val_good_paths = split_good_images(good_images, val_ratio, seed)

    # 先用纯 Python 校验元数据字段和输出目录，避免训练后才因参数或覆写冲突失败。
    build_model_meta(
        encoder=encoder,
        size=size,
        onnx_opset=MIN_OPSET,
        data_label=data_label,
        anomalib_version="0.0.0",
        name=name,
        license_expr=license_expr,
        source=source,
    )
    check_output_dir(out_dir)

    if not defect_images:
        print(
            "warning: no defect images provided; threshold will be set to the highest anomaly "
            "score among validation good images (adding a few defect images is recommended)",
            file=sys.stderr,
        )

    import lightning.pytorch as pl
    import torch
    from anomalib.engine import Engine
    from anomalib.models.image.dinomaly import Dinomaly
    from anomalib.pre_processing import PreProcessor
    from torchvision.transforms.v2 import Compose, Normalize, Resize

    anomalib_ver = _package_version("anomalib", "anomalib")
    torch_ver = _package_version("torch", "torch")
    resolved_device = _resolve_device(device)
    pl.seed_everything(seed, workers=True)

    # 替换默认的 Resize(448)+CenterCrop(392)：直接拉伸到 SxS、不裁剪、不抗锯齿。
    pre_processor = PreProcessor(
        transform=Compose(
            [
                Resize((size, size), antialias=False),
                Normalize(mean=list(IMAGENET_MEAN), std=list(IMAGENET_STD)),
            ]
        )
    )
    with _local_encoder_weights(encoder_weights):
        model = Dinomaly(
            encoder_name=encoder_name,
            use_context_recentering=context_recentering,
            pre_processor=pre_processor,
            post_processor=True,
            evaluator=False,
            visualizer=False,
        )
    datamodule, val_samples = _build_datamodule(
        train_paths=train_paths,
        val_good_paths=val_good_paths,
        val_defect_paths=defect_images,
        size=size,
        batch_size=batch_size,
    )

    # 训练中的文件有几百 MB，放在输出目录的盘上，不占系统盘。
    out_parent = out_dir if out_dir.is_dir() else None
    with tempfile.TemporaryDirectory(prefix="oi_dinomaly_train_", dir=out_parent) as tmp:
        tmp_dir = Path(tmp)
        hooks.stage("train")
        train_start = time.perf_counter()
        try:
            # 训练阶段跳过每 epoch 重复验证，跑满 max_steps 步后再统一验证一次定阈值和范围。
            Engine(
                max_steps=max_steps,
                max_epochs=-1,
                accelerator=resolved_device,
                devices=1,
                limit_val_batches=0,
                logger=False,
                callbacks=[_progress_callback(hooks, max_steps)],
                default_root_dir=tmp_dir / "fit",
            ).fit(model=model, datamodule=datamodule)
            hooks.stage("evaluate")
            Engine(
                accelerator=resolved_device,
                devices=1,
                logger=False,
                default_root_dir=tmp_dir / "val",
            ).validate(model=model, datamodule=datamodule, verbose=False)
        except Exception as exc:
            if resolved_device == "mps" and "mps" in str(exc).lower():
                raise RuntimeError(
                    f"MPS training failed ({exc}); try setting "
                    "PYTORCH_ENABLE_MPS_FALLBACK=1 or passing --device cpu"
                ) from exc
            raise
        train_elapsed_sec = time.perf_counter() - train_start

        # 切回 CPU 推理验证集并导出 ONNX，避免 MPS 上 dynamo 导出不兼容算子。
        model = model.eval().cpu()
        validation_records: list[dict[str, Any]] = []
        val_labels: list[int] = []
        val_scores: list[float] = []
        with torch.no_grad():
            for sample_path, sample_label in val_samples:
                tensor = load_and_preprocess_image(sample_path, size).unsqueeze(0)
                pre = model.pre_processor(tensor) if model.pre_processor else tensor
                raw_out = model.model(pre)
                raw_score = float(raw_out.pred_score[0].item())
                post_out = model.post_processor(raw_out) if model.post_processor else raw_out
                score = float(post_out.pred_score[0].item())
                if not math.isfinite(raw_score) or not math.isfinite(score):
                    raise RuntimeError(
                        f"model produced non-finite anomaly score "
                        f"(raw={raw_score}, normalized={score}) on {sample_path}"
                    )
                val_labels.append(sample_label)
                val_scores.append(score)
                validation_records.append(
                    {
                        "filename": sample_path.name,
                        "label": "defect" if sample_label == 1 else "good",
                        "raw_score": raw_score,
                        "score": score,
                    }
                )

        hooks.stage("export")
        exported_onnx, _ = _export_dinomaly_onnx(model, tmp_dir / "export", size)
        inputs, outputs, actual_opset = _inspect_exported_onnx(exported_onnx)
        validate_onnx_io(inputs, outputs, size, default_opset=actual_opset)

        meta = build_model_meta(
            encoder=encoder,
            size=size,
            onnx_opset=actual_opset,
            data_label=data_label,
            anomalib_version=anomalib_ver,
            name=name,
            license_expr=license_expr,
            source=source,
        )

        pp = model.post_processor
        img_thr = _finite_or_none(pp.image_threshold) if pp else None
        img_min = _finite_or_none(pp.image_min) if pp else None
        img_max = _finite_or_none(pp.image_max) if pp else None
        good_raw = [r["raw_score"] for r in validation_records if r["label"] == "good"]
        defect_raw = [r["raw_score"] for r in validation_records if r["label"] == "defect"]
        good_scores = [r["score"] for r in validation_records if r["label"] == "good"]
        defect_scores = [r["score"] for r in validation_records if r["label"] == "defect"]
        report: dict[str, Any] = {
            "anomalib_version": anomalib_ver,
            "torch_version": torch_ver,
            "encoder": encoder,
            "encoder_name": encoder_name,
            "size": size,
            "max_steps": max_steps,
            "batch_size": batch_size,
            "val_ratio": val_ratio,
            "seed": seed,
            "context_recentering": context_recentering,
            "device": resolved_device,
            "onnx_opset": actual_opset,
            "train_good_count": len(train_paths),
            "val_good_count": len(val_good_paths),
            "val_defect_count": len(defect_images),
            "train_time_sec": round(train_elapsed_sec, 3),
            "post_processor": {
                "image_threshold": img_thr,
                "image_min": img_min,
                "image_max": img_max,
                "pixel_threshold": _finite_or_none(pp.pixel_threshold) if pp else None,
                "pixel_min": _finite_or_none(pp.pixel_min) if pp else None,
                "pixel_max": _finite_or_none(pp.pixel_max) if pp else None,
            },
            "val_good_raw_score_range": {"min": min(good_raw), "max": max(good_raw)},
            "val_good_score_range": {"min": min(good_scores), "max": max(good_scores)},
            "validation_samples": validation_records,
        }
        suggested_threshold: float | None = None
        if defect_scores:
            report["val_defect_raw_score_range"] = {
                "min": min(defect_raw),
                "max": max(defect_raw),
            }
            report["val_defect_score_range"] = {
                "min": min(defect_scores),
                "max": max(defect_scores),
            }
            suggested_threshold = compute_suggested_threshold(
                good_raw_scores=good_raw,
                defect_raw_scores=defect_raw,
                image_threshold=img_thr,
                image_min=img_min,
                image_max=img_max,
            )
            report["suggested_threshold"] = suggested_threshold
            report["metrics"] = compute_image_metrics(val_labels, val_scores, threshold=0.5)

        staged_json = tmp_dir / "model.json"
        meta.save(staged_json)
        reloaded = ModelMeta.load(staged_json)
        staged_report = tmp_dir / "train_report.json"
        staged_report.write_text(
            json.dumps(report, indent=2, ensure_ascii=False, allow_nan=False) + "\n",
            encoding="utf-8",
        )

        existed_before = out_dir.exists()
        check_output_dir(out_dir)
        out_dir.mkdir(parents=True, exist_ok=True)
        targets = (out_dir / "model.onnx", out_dir / "model.json", out_dir / "train_report.json")
        try:
            shutil.move(str(exported_onnx), str(targets[0]))
            shutil.move(str(staged_json), str(targets[1]))
            shutil.move(str(staged_report), str(targets[2]))
        except BaseException:
            for target in targets:
                target.unlink(missing_ok=True)
            if not existed_before:
                try:
                    out_dir.rmdir()
                except OSError:
                    pass
            raise

    summary = (
        f"trained and exported {reloaded.architecture} -> {out_dir}\n"
        f"  device: {resolved_device}, steps: {max_steps}, time: {train_elapsed_sec:.1f}s\n"
        f"  input: [batch, 3, {size}, {size}] (float32, rgb), opset: {reloaded.onnx_opset}\n"
        f"  split: train_good={len(train_paths)}, val_good={len(val_good_paths)}, "
        f"val_defect={len(defect_images)}\n"
        f"  val good score: [{min(good_scores):.4f}, {max(good_scores):.4f}] "
        f"(raw [{min(good_raw):.4f}, {max(good_raw):.4f}])"
    )
    if defect_scores:
        m = report["metrics"]
        summary += (
            f"\n  val defect score: [{min(defect_scores):.4f}, {max(defect_scores):.4f}] "
            f"(raw [{min(defect_raw):.4f}, {max(defect_raw):.4f}])"
            f"\n  metrics (threshold 0.5): image_auroc={m['image_auroc']:.4f}, "
            f"image_f1={m['image_f1']:.4f}, missed={m['false_negatives']}, "
            f"false_alarm={m['false_positives']}"
        )
        if suggested_threshold is not None:
            summary += (
                f"\n  suggested threshold: {suggested_threshold:.4f} "
                "(set anomaly.dinomaly param 'threshold' to this value in your flow)"
            )
        else:
            summary += (
                "\n  suggested threshold: none (good and defect raw scores overlap; "
                f"at 0.5: missed={m['false_negatives']}, false_alarm={m['false_positives']})"
            )
    print(summary)
    return reloaded, report


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="python3 -m oi_tools.train_dinomaly",
        description="使用 anomalib 2.9 Dinomaly 训练缺陷检测模型并导出 model.onnx 与 model.json。",
    )
    p.add_argument("--good", required=True, type=Path, help="良品目录（不递归，至少 10 张）")
    p.add_argument("--out", required=True, type=Path, help="输出目录（已有产物时报错不覆盖）")
    p.add_argument("--defect", type=Path, default=None, help="可选缺陷目录（仅用于验证定阈值）")
    p.add_argument("--encoder", default="small", help="编码器规模：small / base / large")
    p.add_argument("--size", type=int, default=DEFAULT_SIZE, help="输入边长（14 倍数，112~1008）")
    p.add_argument("--max-steps", type=int, default=5000, help="训练步数（默认 5000）")
    p.add_argument("--batch-size", type=int, default=8, help="批大小（默认 8）")
    p.add_argument("--val-ratio", type=float, default=0.2, help="验证集良品比例 (0, 1)")
    p.add_argument("--seed", type=int, default=0, help="随机种子（默认 0）")
    p.add_argument(
        "--context-recentering",
        action="store_true",
        help="开启 Dinomaly2 的 Context-Aware Recentering（默认关闭）",
    )
    p.add_argument("--name", default=None, help="模型名（默认 dinomaly-<encoder>-<良品目录名>）")
    p.add_argument(
        "--license", dest="license_expr", default="Apache-2.0", help="SPDX 许可证表达式"
    )
    p.add_argument("--source", default="", help="model.json 的 source 字段（留空自动生成）")
    p.add_argument(
        "--device",
        default="auto",
        help="设备：auto / cpu / mps / cuda（MPS 遇不支持算子可设 PYTORCH_ENABLE_MPS_FALLBACK=1）",
    )
    return p


def main(argv: Sequence[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    try:
        train_and_export_dinomaly(
            good_dir=args.good,
            out_dir=args.out,
            defect_dir=args.defect,
            encoder=args.encoder,
            size=args.size,
            max_steps=args.max_steps,
            batch_size=args.batch_size,
            val_ratio=args.val_ratio,
            seed=args.seed,
            context_recentering=args.context_recentering,
            name=args.name,
            license_expr=args.license_expr,
            source=args.source,
            device=args.device,
        )
    except Exception as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
