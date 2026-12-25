# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""使用 anomalib 2.9 的 Dinomaly 只用良品图训练缺陷检测模型并导出为 model.onnx 与 model.json。

anomalib / torch / torchvision / onnx / numpy / cv2 均在函数内部按需导入，未安装时仍可导入
本模块并运行全部纯函数单元测试。预处理纯函数与 docs/ARCHITECTURE.md“模型元数据 model.json”
以及 C++ 算子的规则逐条一致。
"""
from __future__ import annotations

import argparse
import math
import random
import sys
import tempfile
import time
from collections.abc import Sequence
from pathlib import Path
from typing import Any

from oi_tools.anomaly_common import (
    DEFAULT_SIZE,
    DEVICES,
    EXPORT_OPSET_CANDIDATES,
    IMAGENET_MEAN,
    IMAGENET_STD,
    MIN_GOOD_IMAGES,
    MIN_OPSET,
    StepHooks,
    _inspect_exported_onnx,
    _is_int,
    _local_encoder_weights,
    _package_version,
    _resolve_device,
    check_output_dir,
    compute_image_metrics,
    compute_suggested_threshold,
    list_good_and_defect_images,
    load_and_preprocess_image,
    validate_encoder,
    validate_onnx_io,
    validate_size,
    write_anomaly_outputs,
)
from oi_tools.model_meta import SCHEMA_VERSION, ModelMeta

MAX_CACHE_BYTES = 2 * 1024 * 1024 * 1024  # 训练+验证集缓存总字节上限（2 GiB）
LOSS_POINTS = 200  # 损失曲线大约画这么多个点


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


def dataset_cache_capacity(size: int, max_cache_bytes: int = MAX_CACHE_BYTES) -> int:
    """按字节上限计算训练与验证集总计最多可常驻内存的 float32 [3, size, size] 图像张数。"""
    validate_size(size)
    if not _is_int(max_cache_bytes) or max_cache_bytes < 0:
        raise ValueError(f"max_cache_bytes must be a non-negative integer, got {max_cache_bytes!r}")
    bytes_per_image = 3 * size * size * 4
    return max_cache_bytes // bytes_per_image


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

        reloaded = write_anomaly_outputs(exported_onnx, meta, report, out_dir, tmp_dir)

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
