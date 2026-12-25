# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""用 DINOv2-small 提取良品局部特征建特征库（PatchCore），导出为 model.onnx 与 model.json。

不训练神经网络参数：每张良品过一遍带寄存器的 DINOv2-small 得到归一化局部特征，多于上限时用
anomalib 的 KCenterGreedy 采样，再用留一法给良品打分定阈值，把编码器、特征库、打分和归一化
合并导出为单文件 ONNX。torch / timm / anomalib / onnx / onnxruntime / numpy / cv2 均按需导入。
"""
from __future__ import annotations

import argparse
import math
import random
import sys
import tempfile
import time
from collections.abc import Callable, Iterable, Sequence
from pathlib import Path
from typing import Any

from oi_tools import anomaly_common as ac
from oi_tools.model_meta import SCHEMA_VERSION, ModelMeta

ARCHITECTURE = "patchcore-small"
ENCODER_KEY = "small"
FEATURE_DIM = 384
BANK_LIMIT = 10000
SCORE_PATCHES = 3  # 整图分数取距离最大的 3 块的平均
THRESHOLD_MARGIN = 1.2  # 阈值取良品最高原始分的 1.2 倍
# 良品最高分低于它时，这些图几乎是同一张：阈值接近 0，什么图都会判成缺陷。
MIN_GOOD_SCORE = 1e-3
MAX_FEATURE_BYTES = 2 * 1024 * 1024 * 1024  # 全部良品特征总内存上限（2 GiB）
PARITY_MAX_DIFF = 1e-3  # ONNX Runtime 与 PyTorch 的最大允许偏差
PARITY_GOOD_SAMPLES = 4
SAMPLING_REPORT_EVERY = 100  # 挑特征时每挑这么多个报一次进度
SAMPLING_COST = 4  # 挑特征大约是提特征的几倍时间，只用来估进度
FORBIDDEN_ONNX_OPS: frozenset[str] = frozenset({"NonZero", "Loop", "If"})


def check_feature_memory(
    num_good: int, size: int, *, feature_dim: int = FEATURE_DIM, max_bytes: int = MAX_FEATURE_BYTES
) -> int:
    """估算全部良品局部特征占用的内存字节数，超限时报错提醒减少张数或改小输入边长。"""
    ac.validate_size(size)
    if not ac._is_int(num_good) or num_good <= 0:
        raise ValueError(f"num_good must be a positive integer, got {num_good!r}")
    total_bytes = num_good * (size // ac.SIZE_MULTIPLE) ** 2 * feature_dim * 4
    if total_bytes > max_bytes:
        raise ValueError(
            f"good image features need {total_bytes / 1024**3:.2f} GiB "
            f"({num_good} images at {size}x{size}), exceeding the {max_bytes / 1024**3:.1f} GiB "
            "limit; use fewer good images or a smaller --size"
        )
    return total_bytes


def validate_patchcore_params(
    *, size: int, batch_size: int, seed: int, device: str, bank_limit: int = BANK_LIMIT
) -> None:
    """校验良品比对建库与导出参数。"""
    ac.validate_size(size)
    if not ac._is_int(batch_size) or batch_size <= 0:
        raise ValueError(f"batch_size must be a positive integer, got {batch_size!r}")
    if not ac._is_int(seed):
        raise ValueError(f"seed must be an integer, got {seed!r}")
    if device not in ac.DEVICES:
        raise ValueError(f"unsupported device {device!r}; expected one of {ac.DEVICES}")
    if not ac._is_int(bank_limit) or bank_limit < 2:
        raise ValueError(f"bank_limit must be an integer >= 2, got {bank_limit!r}")


def compute_thresholds(
    good_raw_scores: Sequence[float], max_good_patch_dist: float
) -> tuple[float, float]:
    """按良品留一法最高分和单块最大距离的 1.2 倍定阈值，良品几乎是同一张图时报错。"""
    if not good_raw_scores:
        raise ValueError("good_raw_scores must not be empty")
    highest = max(float(s) for s in good_raw_scores)
    if highest < MIN_GOOD_SCORE:
        raise ValueError(
            f"the good images are almost identical (highest score {highest:.2g}, "
            f"at least {MIN_GOOD_SCORE} is needed); use photos of different parts"
        )
    return THRESHOLD_MARGIN * highest, THRESHOLD_MARGIN * float(max_good_patch_dist)


def normalize_score(raw_score: float, threshold: float) -> float:
    """按 min=0、max=2*threshold 归一化并裁到 [0, 1]，0.5 恰好对应 threshold。"""
    if not math.isfinite(raw_score) or not math.isfinite(threshold) or threshold <= 0.0:
        raise ValueError(f"invalid score/threshold: raw={raw_score!r}, threshold={threshold!r}")
    return min(1.0, max(0.0, raw_score / (2.0 * threshold)))


def validate_onnx_no_dynamic_ops(op_types: Iterable[str]) -> None:
    """拒绝包含数据相关动态形状算子（NonZero / Loop / If）的图，确保 TensorRT 可编译。"""
    found = sorted({op for op in op_types if op in FORBIDDEN_ONNX_OPS})
    if found:
        raise ValueError(f"exported ONNX contains disallowed dynamic ops: {', '.join(found)}")


def build_model_meta(
    *,
    size: int,
    onnx_opset: int,
    data_label: str,
    name: str | None = None,
    license_expr: str = "Apache-2.0",
    source: str = "",
) -> ModelMeta:
    """构造并校验 patchcore-small 的 ModelMeta（mean 全 0、std 全 1，ImageNet 归一化在图内）。"""
    ac.validate_size(size)
    _, hf_repo = ac.ENCODERS[ENCODER_KEY]
    label = data_label.strip()
    resolved_name = (
        name.strip()
        if (name is not None and name.strip())
        else (f"{ARCHITECTURE}-{label}" if label else ARCHITECTURE)
    )
    resolved_source = (
        source.strip()
        or f"OpenInspect PatchCore; encoder {hf_repo} (Apache-2.0); trained on {label or 'custom'}"
    )
    meta = ModelMeta(
        name=resolved_name,
        task="anomaly",
        architecture=ARCHITECTURE,
        license=license_expr,
        input_width=size,
        input_height=size,
        input_channels=3,
        source=resolved_source,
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


def build_train_report(
    *,
    anomalib_version: str,
    torch_version: str,
    size: int,
    batch_size: int,
    seed: int,
    device: str,
    onnx_opset: int,
    good_count: int,
    bank_size: int,
    val_defect_count: int,
    train_time_sec: float,
    image_threshold: float,
    pixel_threshold: float,
    validation_records: Sequence[dict[str, Any]],
) -> dict[str, Any]:
    """组装与 Dinomaly 界面读取兼容的 train_report.json，不写不适用的步数与划分字段。"""
    encoder_name, _ = ac.ENCODERS[ENCODER_KEY]
    records = list(validation_records)
    good_raw = [float(r["raw_score"]) for r in records if r["label"] == "good"]
    defect_raw = [float(r["raw_score"]) for r in records if r["label"] == "defect"]
    good_scores = [float(r["score"]) for r in records if r["label"] == "good"]
    defect_scores = [float(r["score"]) for r in records if r["label"] == "defect"]
    if not good_scores:
        raise ValueError("validation_records must contain at least one good sample")

    image_max = 2.0 * image_threshold
    report: dict[str, Any] = {
        "anomalib_version": anomalib_version,
        "torch_version": torch_version,
        "encoder": ENCODER_KEY,
        "encoder_name": encoder_name,
        "size": size,
        "batch_size": batch_size,
        "seed": seed,
        "device": device,
        "onnx_opset": onnx_opset,
        "good_count": good_count,
        "bank_size": bank_size,
        "val_defect_count": val_defect_count,
        "train_time_sec": round(train_time_sec, 3),
        "post_processor": {
            "image_threshold": image_threshold,
            "image_min": 0.0,
            "image_max": image_max,
            "pixel_threshold": pixel_threshold,
            "pixel_min": 0.0,
            "pixel_max": 2.0 * pixel_threshold,
        },
        "val_good_raw_score_range": {"min": min(good_raw), "max": max(good_raw)},
        "val_good_score_range": {"min": min(good_scores), "max": max(good_scores)},
        "validation_samples": records,
    }
    if defect_scores:
        labels = [1 if r["label"] == "defect" else 0 for r in records]
        scores = [float(r["score"]) for r in records]
        report["val_defect_raw_score_range"] = {"min": min(defect_raw), "max": max(defect_raw)}
        report["val_defect_score_range"] = {"min": min(defect_scores), "max": max(defect_scores)}
        # 归一化分数最高是 1，算子只在分数大于阈值时判不合格。缺陷的原始分先截到 image_max，
        # 不然缺陷很明显时建议阈值会算成 1，什么缺陷都查不出来。
        report["suggested_threshold"] = ac.compute_suggested_threshold(
            good_raw_scores=good_raw,
            defect_raw_scores=[min(raw, image_max) for raw in defect_raw],
            image_threshold=image_threshold,
            image_min=0.0,
            image_max=image_max,
        )
        report["metrics"] = ac.compute_image_metrics(labels, scores, threshold=0.5)
    return report


def _create_patchcore_net(
    encoder: Any, bank_t: Any, image_threshold: float, pixel_threshold: float, size: int
) -> Any:
    import torch
    import torch.nn as nn
    import torch.nn.functional as F

    grid = size // ac.SIZE_MULTIPLE

    class PatchCoreNet(nn.Module):
        """编码器、特征库、打分、归一化都在一张图里；输入 [B, 3, S, S]，RGB，0~1。"""

        def __init__(self) -> None:
            super().__init__()
            self.encoder = encoder
            self.register_buffer(
                "mean", torch.tensor(ac.IMAGENET_MEAN, dtype=torch.float32).view(1, 3, 1, 1)
            )
            self.register_buffer(
                "std", torch.tensor(ac.IMAGENET_STD, dtype=torch.float32).view(1, 3, 1, 1)
            )
            self.register_buffer("bank_t", bank_t.to(dtype=torch.float32).contiguous())

        def features(self, x: Any) -> Any:  # [B, 块数, 384]，每个长度为 1
            tokens = self.encoder.forward_features((x - self.mean) / self.std)
            return F.normalize(tokens[:, self.encoder.num_prefix_tokens :], dim=-1)

        def forward(self, x: Any) -> tuple[Any, Any]:
            distance = 1.0 - (self.features(x) @ self.bank_t).amax(-1)
            score = distance.topk(SCORE_PATCHES, dim=1).values.mean(1)
            heat = F.interpolate(
                distance.reshape(-1, 1, grid, grid),
                size=(size, size),
                mode="bilinear",
                align_corners=False,
            )
            return (
                (score / (2.0 * image_threshold)).clamp(0.0, 1.0),
                (heat / (2.0 * pixel_threshold)).clamp(0.0, 1.0),
            )

    return PatchCoreNet()


def select_memory_bank(
    good_features: Any,
    *,
    bank_limit: int = BANK_LIMIT,
    seed: int = 0,
    device: str = "cpu",
    on_picked: Callable[[int, int], None] | None = None,
) -> tuple[Any, Any]:
    """拼接全部良品局部特征，超上限时用 KCenterGreedy 采样并保留各特征的来源图号。

    挑的时候隔一阵调用一次 on_picked(挑了几个, 一共挑几个)，挑完再调用一次。
    """
    import numpy as np
    import torch
    from anomalib.models.components import KCenterGreedy

    num_images, patches_per_image, dim = good_features.shape
    flat = good_features.reshape(num_images * patches_per_image, dim).contiguous()
    image_ids = torch.arange(num_images, dtype=torch.int64).repeat_interleave(patches_per_image)
    total = int(flat.shape[0])
    if total <= bank_limit:
        return flat, image_ids

    # SparseRandomProjection 用全局 numpy 随机源，KCenterGreedy 初始点用 torch 随机源，一起设种子。
    random.seed(seed)
    np.random.seed(seed)
    torch.manual_seed(seed)
    if torch.cuda.is_available():
        torch.cuda.manual_seed_all(seed)

    class ReportingSampler(KCenterGreedy):
        """每挑一个特征会调用一次 get_new_idx，在这里数个数。"""

        picked = 0

        def get_new_idx(self) -> Any:
            self.picked += 1
            if on_picked is not None and self.picked % SAMPLING_REPORT_EVERY == 0:
                on_picked(self.picked, bank_limit)
            return super().get_new_idx()

    # KCenterGreedy 内部会写 -inf，只在 CUDA 上用显卡，其余设备固定在 CPU 上跑以保稳定可复现。
    work_flat = flat.to("cuda" if device == "cuda" else "cpu")
    sampler = ReportingSampler(embedding=work_flat, sampling_ratio=bank_limit / total)
    sampler.coreset_size = bank_limit  # 避免浮点截断少选 1 个
    indices = sampler.select_coreset_idxs()
    if len(indices) != bank_limit:
        raise RuntimeError(f"KCenterGreedy selected {len(indices)} features, expected {bank_limit}")
    if on_picked is not None:
        on_picked(bank_limit, bank_limit)
    idx_tensor = torch.tensor(indices, dtype=torch.int64)
    return flat[idx_tensor].contiguous(), image_ids[idx_tensor].contiguous()


def score_good_leave_one_out(
    good_features: Any, bank: Any, bank_image_ids: Any, *, score_patches: int = SCORE_PATCHES
) -> tuple[list[float], float]:
    """留一法给每张良品打分：第 i 张只与库里其余图的特征比，返回 (每张原始分, 最大单块距离)。"""
    bank_t = bank.t().contiguous()
    good_raw_scores: list[float] = []
    max_patch_dist = 0.0
    for i in range(int(good_features.shape[0])):
        keep = bank_image_ids != i
        if not bool(keep.any()):
            raise RuntimeError(f"memory bank has no features outside good image {i}")
        distance = (1.0 - (good_features[i] @ bank_t[:, keep]).amax(dim=-1)).clamp_min(0.0)
        k = min(score_patches, int(distance.numel()))
        raw_score = float(distance.topk(k).values.mean().item())
        patch_max = float(distance.max().item())
        if not math.isfinite(raw_score) or not math.isfinite(patch_max):
            raise RuntimeError(f"non-finite leave-one-out distance for good image {i}")
        good_raw_scores.append(raw_score)
        max_patch_dist = max(max_patch_dist, patch_max)
    return good_raw_scores, max_patch_dist


def _extract_features(
    encoder: Any,
    image_paths: Sequence[Path],
    *,
    size: int,
    batch_size: int,
    device: str,
    on_images: Callable[[int], None] | None = None,
) -> Any:
    """分批预处理并用编码器提取 L2 归一化局部特征，返回 CPU float32 张量 [N, 块数, D]。"""
    import torch
    import torch.nn.functional as F

    mean = torch.tensor(ac.IMAGENET_MEAN, dtype=torch.float32, device=device).view(1, 3, 1, 1)
    std = torch.tensor(ac.IMAGENET_STD, dtype=torch.float32, device=device).view(1, 3, 1, 1)
    prefix = int(encoder.num_prefix_tokens)
    total = len(image_paths)
    batches: list[Any] = []
    done = 0
    with torch.no_grad():
        for start in range(0, total, batch_size):
            batch_paths = image_paths[start : start + batch_size]
            batch = torch.stack(
                [ac.load_and_preprocess_image(p, size) for p in batch_paths], dim=0
            ).to(device=device, dtype=torch.float32)
            tokens = encoder.forward_features((batch - mean) / std)
            batches.append(
                F.normalize(tokens[:, prefix:], dim=-1).to(device="cpu", dtype=torch.float32)
            )
            done += len(batch_paths)
            if on_images is not None:
                on_images(done)
    return torch.cat(batches, dim=0).contiguous()


def _collect_onnx_op_types(graph: Any) -> list[str]:
    ops: list[str] = []
    for node in graph.node:
        ops.append(node.op_type)
        for attr in node.attribute:
            if attr.g and attr.g.node:
                ops.extend(_collect_onnx_op_types(attr.g))
            for sub in attr.graphs:
                ops.extend(_collect_onnx_op_types(sub))
    return ops


def _export_patchcore_onnx(net: Any, export_root: Path, size: int) -> Path:
    """固定批大小 1 导出单文件 ONNX，先试 opset 17 再退回 18。"""
    import torch

    dummy = torch.zeros(1, 3, size, size, dtype=torch.float32)
    last_error: Exception | None = None
    for idx, opset in enumerate(ac.EXPORT_OPSET_CANDIDATES):
        attempt_dir = export_root / f"opset_{opset}"
        attempt_dir.mkdir(parents=True, exist_ok=True)
        onnx_path = attempt_dir / "model.onnx"
        try:
            torch.onnx.export(
                net,
                (dummy,),
                str(onnx_path),
                input_names=["input"],
                output_names=["pred_score", "anomaly_map"],
                opset_version=opset,
                dynamo=True,
                external_data=False,
            )
            return onnx_path
        except Exception as exc:
            last_error = exc
            if idx + 1 < len(ac.EXPORT_OPSET_CANDIDATES):
                next_opset = ac.EXPORT_OPSET_CANDIDATES[idx + 1]
                print(
                    f"warning: ONNX export with opset {opset} failed ({exc}); "
                    f"retrying with opset {next_opset}",
                    file=sys.stderr,
                )
    assert last_error is not None
    raise RuntimeError(
        f"ONNX export failed for opsets {ac.EXPORT_OPSET_CANDIDATES}: {last_error}"
    ) from last_error


def _verify_onnx_parity(
    net: Any, onnx_path: Path, sample_paths: Sequence[Path], *, size: int
) -> tuple[float, float]:
    """用 ONNX Runtime 重跑样本并与 PyTorch 对比分数和热力图，超过误差上限即报错。"""
    import numpy as np
    import onnxruntime as ort
    import torch

    sess = ort.InferenceSession(str(onnx_path), providers=["CPUExecutionProvider"])
    worst_score_diff, worst_map_diff = 0.0, 0.0
    with torch.no_grad():
        for path in sample_paths:
            tensor = ac.load_and_preprocess_image(path, size).unsqueeze(0)
            pt_score_t, pt_map_t = net(tensor)
            pt_score, pt_map = float(pt_score_t[0].item()), pt_map_t.numpy()
            ort_score_arr, ort_map = sess.run(
                ["pred_score", "anomaly_map"], {"input": tensor.numpy()}
            )
            ort_score = float(np.asarray(ort_score_arr).reshape(-1)[0])
            ort_map_arr = np.asarray(ort_map, dtype=np.float32)
            if not (
                math.isfinite(pt_score)
                and math.isfinite(ort_score)
                and bool(np.isfinite(pt_map).all())
                and bool(np.isfinite(ort_map_arr).all())
            ):
                raise RuntimeError(f"non-finite output during ONNX parity check on {path}")
            if ort_map_arr.shape != pt_map.shape:
                raise RuntimeError(
                    f"anomaly_map shape mismatch on {path}: {pt_map.shape} vs {ort_map_arr.shape}"
                )
            score_diff = abs(ort_score - pt_score)
            map_diff = float(np.max(np.abs(ort_map_arr - pt_map)))
            worst_score_diff = max(worst_score_diff, score_diff)
            worst_map_diff = max(worst_map_diff, map_diff)
            if score_diff > PARITY_MAX_DIFF or map_diff > PARITY_MAX_DIFF:
                raise RuntimeError(
                    f"ONNX Runtime output diverges from PyTorch on {path.name}: "
                    f"score_diff={score_diff:.6g}, map_diff={map_diff:.6g} "
                    f"(limit {PARITY_MAX_DIFF})"
                )
    return worst_score_diff, worst_map_diff


def train_and_export_patchcore(
    *, good_dir: Path, out_dir: Path, defect_dir: Path | None = None, **options: Any
) -> tuple[ModelMeta, dict[str, Any]]:
    """用一个良品目录和可选的缺陷目录建库并导出，别的参数同 train_on_images。"""
    good_images, defect_images = ac.list_good_and_defect_images(good_dir, defect_dir)
    return train_on_images(good_images, defect_images, out_dir, data_label=good_dir.name, **options)


def train_on_images(
    good_images: Sequence[Path],
    defect_images: Sequence[Path],
    out_dir: Path,
    *,
    data_label: str,
    size: int = ac.DEFAULT_SIZE,
    batch_size: int = 8,
    seed: int = 0,
    name: str | None = None,
    license_expr: str = "Apache-2.0",
    source: str = "",
    device: str = "auto",
    encoder_weights: Path | None = None,
    hooks: ac.StepHooks | None = None,
    bank_limit: int = BANK_LIMIT,
) -> tuple[ModelMeta, dict[str, Any]]:
    """用良品图建 PatchCore 特征库、留一法打分、导出单文件 ONNX 并原子写出产物。"""
    hooks = hooks or ac.StepHooks()
    validate_patchcore_params(
        size=size, batch_size=batch_size, seed=seed, device=device, bank_limit=bank_limit
    )
    if len(good_images) < ac.MIN_GOOD_IMAGES:
        raise ValueError(
            f"at least {ac.MIN_GOOD_IMAGES} good images are required, got {len(good_images)}"
        )
    check_feature_memory(len(good_images), size)
    if encoder_weights is not None and not encoder_weights.is_file():
        raise FileNotFoundError(f"encoder weights file not found: {encoder_weights}")

    build_model_meta(
        size=size,
        onnx_opset=ac.MIN_OPSET,
        data_label=data_label,
        name=name,
        license_expr=license_expr,
        source=source,
    )
    ac.check_output_dir(out_dir)

    import onnx
    import timm
    import torch

    anomalib_ver = ac._package_version("anomalib", "anomalib")
    torch_ver = ac._package_version("torch", "torch")
    resolved_device = ac._resolve_device(device)
    encoder_name, _ = ac.ENCODERS[ENCODER_KEY]

    with ac._local_encoder_weights(encoder_weights):
        encoder = timm.create_model(encoder_name, pretrained=True, img_size=size, num_classes=0)
    encoder = encoder.eval().to(resolved_device)

    out_parent = out_dir if out_dir.is_dir() else None
    with tempfile.TemporaryDirectory(prefix="oi_patchcore_", dir=out_parent) as tmp:
        tmp_dir = Path(tmp)
        start_time = time.perf_counter()

        hooks.stage("train")
        # 进度按图数算：提特征一张算 1 步；特征多于上限要挑时，挑的过程折成 SAMPLING_COST 倍的步数。
        num_good = len(good_images)
        needs_sampling = num_good * (size // ac.SIZE_MULTIPLE) ** 2 > bank_limit
        sampling_steps = num_good * SAMPLING_COST if needs_sampling else 0
        total_steps = num_good + sampling_steps
        good_features = _extract_features(
            encoder, good_images, size=size, batch_size=batch_size, device=resolved_device,
            on_images=lambda done: hooks.step_finished(done, total_steps),
        )
        bank, bank_image_ids = select_memory_bank(
            good_features, bank_limit=bank_limit, seed=seed, device=resolved_device,
            on_picked=lambda done, total: hooks.step_finished(
                num_good + sampling_steps * done // total, total_steps
            ),
        )

        hooks.stage("evaluate")
        good_raw_scores, max_good_patch_dist = score_good_leave_one_out(
            good_features, bank, bank_image_ids
        )
        image_threshold, pixel_threshold = compute_thresholds(good_raw_scores, max_good_patch_dist)

        validation_records: list[dict[str, Any]] = [
            {
                "filename": p.name,
                "label": "good",
                "raw_score": raw,
                "score": normalize_score(raw, image_threshold),
            }
            for p, raw in zip(good_images, good_raw_scores, strict=True)
        ]
        if defect_images:
            defect_features = _extract_features(
                encoder, defect_images, size=size, batch_size=batch_size, device=resolved_device
            )
            bank_t = bank.t().contiguous()
            with torch.no_grad():
                for path, feat in zip(defect_images, defect_features, strict=True):
                    distance = (1.0 - (feat @ bank_t).amax(dim=-1)).clamp_min(0.0)
                    raw = float(distance.topk(SCORE_PATCHES).values.mean().item())
                    if not math.isfinite(raw):
                        raise RuntimeError(f"non-finite anomaly score on defect image {path}")
                    validation_records.append(
                        {
                            "filename": path.name,
                            "label": "defect",
                            "raw_score": raw,
                            "score": normalize_score(raw, image_threshold),
                        }
                    )

        train_elapsed_sec = time.perf_counter() - start_time

        hooks.stage("export")
        net = _create_patchcore_net(
            encoder.cpu(), bank.t().contiguous(), image_threshold, pixel_threshold, size
        ).eval()
        exported_onnx = _export_patchcore_onnx(net, tmp_dir / "export", size)
        inputs, outputs, actual_opset = ac._inspect_exported_onnx(exported_onnx)
        ac.validate_onnx_io(inputs, outputs, size, default_opset=actual_opset)
        if inputs[0].shape[0] != 1:
            raise ValueError(f"expected static batch size 1, got {list(inputs[0].shape)}")
        if len(outputs) != 2 or {o.name for o in outputs} != {"pred_score", "anomaly_map"}:
            raise ValueError(
                f"expected only outputs 'pred_score' and 'anomaly_map', "
                f"got {[o.name for o in outputs]}"
            )
        onnx_model = onnx.load(str(exported_onnx), load_external_data=False)
        validate_onnx_no_dynamic_ops(_collect_onnx_op_types(onnx_model.graph))
        _verify_onnx_parity(
            net, exported_onnx, list(good_images[:PARITY_GOOD_SAMPLES]) + list(defect_images),
            size=size,
        )

        meta = build_model_meta(
            size=size,
            onnx_opset=actual_opset,
            data_label=data_label,
            name=name,
            license_expr=license_expr,
            source=source,
        )
        report = build_train_report(
            anomalib_version=anomalib_ver,
            torch_version=torch_ver,
            size=size,
            batch_size=batch_size,
            seed=seed,
            device=resolved_device,
            onnx_opset=actual_opset,
            good_count=len(good_images),
            bank_size=int(bank.shape[0]),
            val_defect_count=len(defect_images),
            train_time_sec=train_elapsed_sec,
            image_threshold=image_threshold,
            pixel_threshold=pixel_threshold,
            validation_records=validation_records,
        )
        reloaded = ac.write_anomaly_outputs(exported_onnx, meta, report, out_dir, tmp_dir)

    good_scores = [r["score"] for r in validation_records if r["label"] == "good"]
    print(
        f"built and exported {reloaded.architecture} -> {out_dir}\n"
        f"  device: {resolved_device}, bank: {report['bank_size']}, "
        f"time: {train_elapsed_sec:.1f}s\n"
        f"  input: [1, 3, {size}, {size}] (float32, rgb), opset: {reloaded.onnx_opset}\n"
        f"  good: {len(good_images)}, defect: {len(defect_images)}, "
        f"good score: [{min(good_scores):.4f}, {max(good_scores):.4f}]"
    )
    return reloaded, report


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="python3 -m oi_tools.train_patchcore",
        description="用 DINOv2-small 局部特征建 PatchCore 特征库并导出 model.onnx 与 model.json。",
    )
    p.add_argument("--good", required=True, type=Path, help="良品目录（不递归，至少 10 张）")
    p.add_argument("--out", required=True, type=Path, help="输出目录（已有产物时报错不覆盖）")
    p.add_argument("--defect", type=Path, default=None, help="可选缺陷目录（仅用于评估和建议阈值）")
    p.add_argument(
        "--size", type=int, default=ac.DEFAULT_SIZE, help="输入边长（14 倍数，112~1008）"
    )
    p.add_argument("--batch-size", type=int, default=8, help="批大小（默认 8）")
    p.add_argument("--seed", type=int, default=0, help="随机种子（默认 0）")
    p.add_argument("--device", default="auto", help="设备：auto / cpu / mps / cuda")
    p.add_argument("--name", default=None, help="模型名（默认 patchcore-small-<良品目录名>）")
    p.add_argument(
        "--license", dest="license_expr", default="Apache-2.0", help="SPDX 许可证表达式"
    )
    p.add_argument("--source", default="", help="model.json 的 source 字段（留空自动生成）")
    p.add_argument(
        "--encoder-weights",
        type=Path,
        default=None,
        help="本机 DINOv2-small 权重文件（.safetensors）",
    )
    return p


def main(argv: Sequence[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    try:
        train_and_export_patchcore(
            good_dir=args.good,
            out_dir=args.out,
            defect_dir=args.defect,
            size=args.size,
            batch_size=args.batch_size,
            seed=args.seed,
            name=args.name,
            license_expr=args.license_expr,
            source=args.source,
            device=args.device,
            encoder_weights=args.encoder_weights,
        )
    except Exception as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
