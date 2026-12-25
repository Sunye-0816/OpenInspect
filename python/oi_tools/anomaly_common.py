# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""缺陷检测训练工具（Dinomaly、PatchCore）共用的读图、预处理、校验、指标与原子写出逻辑。

torch / onnx / numpy / cv2 / timm 均在函数内部按需导入，未安装时仍可导入本模块并运行全部纯函数测试。
"""
from __future__ import annotations

import json
import math
import shutil
from collections.abc import Iterator, Sequence
from contextlib import contextmanager
from functools import partial
from importlib import metadata as importlib_metadata
from pathlib import Path
from typing import Any

from oi_tools.export_rfdetr import TensorSpec
from oi_tools.export_rfdetr import _inspect_exported_onnx as _rfdetr_inspect_exported_onnx
from oi_tools.model_meta import ModelMeta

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
MIN_SUGGESTED_THRESHOLD = 1e-6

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
    """检查导出的缺陷检测 ONNX 模型默认 opset 与输入输出张量规格（不跑推理）。"""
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


def write_anomaly_outputs(
    exported_onnx: Path,
    meta: ModelMeta,
    report: dict[str, Any],
    out_dir: Path,
    tmp_dir: Path,
) -> ModelMeta:
    """先在临时目录写出并回读 model.json 与 train_report.json，再和 model.onnx 一起挪到输出目录。"""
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
    return reloaded
