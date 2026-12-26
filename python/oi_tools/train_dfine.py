# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""用自己标好的图片训练 D-FINE 目标检测模型（d-fine-nano / d-fine-small），导出并评估。

使用 transformers 的 DFineForObjectDetection，结构参数写死在代码里、不联网取配置；初始权重默认使用
已核对 SHA256 的 Apache-2.0 COCO 权重文件（--coco-weights），不自动下载。transformers、torch、
albumentations、onnx、onnxruntime、safetensors、numpy、cv2 均在函数内部按需导入，未安装时仍可导入
本模块并运行纯 Python 单元测试。
"""
from __future__ import annotations

import argparse
import copy
import json
import math
import os
import pickle
import random
import shutil
import sys
import time
import warnings
from collections.abc import Mapping, Sequence
from importlib import metadata as importlib_metadata
from pathlib import Path
from typing import Any

from oi_tools import detection_metrics as metrics
from oi_tools.anomaly_common import DEVICES, _resolve_device, load_and_preprocess_image
from oi_tools.detection_data import LabeledImage
from oi_tools.detection_training import (
    OUTPUT_FILES,
    WORK_DIR_NAME,
    DataSplit,
    TrainingHooks,
    augmentation,
    build_report,
    check_output_dir,
    evaluate_onnx,
    format_dataset,
    format_summary,
    prepare_split,
    validate_common_args,
)
from oi_tools.detection_training import split_dataset as split_dataset
from oi_tools.export_rfdetr import (
    EXPECTED_OPSET,
    UnsafeCheckpointError,
    WrongVariantError,
    _configure_console_streams,
    _inspect_exported_onnx,
    _safe_print,
    validate_onnx_io,
)
from oi_tools.model_meta import SCHEMA_VERSION, ModelMeta
from oi_tools.rfdetr_init import file_digest

INPUT_SIZE = 640
NUM_QUERIES = 300
GRAD_CLIP_NORM = 0.1
WEIGHT_DECAY = 1e-4
MIN_LR_FACTOR = 0.05
EMA_MAX_DECAY = 0.98
EMA_TAU = 20.0

# 仅允许 Apache-2.0 的 COCO 从头训练权重，按 SHA256 拒绝 Objects365 等其它文件。
COCO_WEIGHTS: dict[str, tuple[str, str]] = {
    "d-fine-nano": (
        "ustc-community/dfine-nano-coco",
        "19e06bdc873da819920a8d373b879721a5b9759d822f8213220bb09abbdab58b",
    ),
    "d-fine-small": (
        "ustc-community/dfine-small-coco",
        "a144baff3a27bfd538fe37b11fa8d4fca5744b8c054b5301e7c699a1379cd18f",
    ),
}
VARIANTS: tuple[str, ...] = tuple(COCO_WEIGHTS)

# HGNetV2Config 与默认值不同的字段，nano / small 仅 out_features 和 out_indices 不同。
_BACKBONE: dict[str, Any] = dict(
    embedding_size=32, hidden_sizes=[128, 256, 512, 1024], stem_channels=[3, 16, 16],
    stage_in_channels=[16, 64, 256, 512], stage_mid_channels=[16, 32, 64, 128],
    stage_out_channels=[64, 256, 512, 1024], stage_num_blocks=[1, 1, 2, 1],
    stage_numb_of_layers=[3, 3, 3, 3], use_learnable_affine_block=True,
    downsample_in_bottleneck=False, downsample_in_first_stage=False, layer_type="basic",
)
_VARIANT_CONFIGS: dict[str, tuple[list[str], list[int], dict[str, Any]]] = {
    "d-fine-nano": (
        ["stage3", "stage4"],
        [3, 4],
        dict(
            encoder_in_channels=[512, 1024], hidden_expansion=0.34, depth_mult=0.5,
            decoder_n_points=[6, 6], decoder_layers=3, encoder_hidden_dim=128,
            encoder_ffn_dim=512, encode_proj_layers=[1], feat_strides=[16, 32], d_model=128,
            decoder_in_channels=[128, 128], decoder_ffn_dim=512, num_feature_levels=2, head_dim=16,
        ),
    ),
    "d-fine-small": (
        ["stage2", "stage3", "stage4"],
        [2, 3, 4],
        dict(
            encoder_in_channels=[256, 512, 1024], hidden_expansion=0.5, depth_mult=0.34,
            decoder_n_points=[3, 6, 3], decoder_layers=3,
        ),
    ),
}
_TIED_PREFIXES = ("class_embed.", "bbox_embed.")
_CLASS_HEAD_MARKERS = ("class_embed", "enc_score_head")


def validate_variant(variant: str) -> str:
    """校验 D-FINE 尺寸名（仅 d-fine-nano / d-fine-small）。"""
    if not isinstance(variant, str) or variant not in COCO_WEIGHTS:
        raise ValueError(f"unsupported variant {variant!r}; supported: {', '.join(VARIANTS)}")
    return variant


def validate_args(args: argparse.Namespace) -> None:
    """检查参数取值；有问题在读数据、建模型之前就报出来。"""
    validate_variant(args.variant)
    validate_common_args(args, ("coco", "random"))
    if args.init == "coco":
        if args.coco_weights is None:
            raise ValueError("--coco-weights is required when --init is coco")
        if not Path(args.coco_weights).is_file():
            raise FileNotFoundError(f"--coco-weights file not found: {args.coco_weights}")
    elif args.coco_weights is not None:
        raise ValueError("--coco-weights is only for --init coco")


def verify_coco_weights(path: Path, variant: str) -> Path:
    """校验本机 COCO 初始权重文件的 SHA256，防止误用禁止的 Objects365 权重或错尺寸文件。"""
    validate_variant(variant)
    if not path.is_file():
        raise FileNotFoundError(f"COCO weights file not found: {path}")
    repo, expected = COCO_WEIGHTS[variant]
    actual = file_digest(path, "sha256")
    if actual != expected:
        raise ValueError(
            f"{path} is not {repo} model.safetensors: expected SHA256 {expected}, got {actual}"
        )
    return path


def build_config(variant: str, num_classes: int) -> Any:
    """按写死的结构参数构造 DFineConfig，不联网。"""
    validate_variant(variant)
    if num_classes < 1:
        raise ValueError(f"num_classes must be at least 1, got {num_classes}")
    os.environ.setdefault("HF_HUB_OFFLINE", "1")
    from transformers import DFineConfig, HGNetV2Config

    out_features, out_indices, extra = _VARIANT_CONFIGS[variant]
    backbone = HGNetV2Config(**_BACKBONE, out_features=out_features, out_indices=out_indices)
    return DFineConfig(backbone_config=backbone, num_labels=num_classes, **extra)


def _strip_tied_keys(state: Mapping[str, Any]) -> dict[str, Any]:
    """去掉与 model.decoder.* 重复的顶层 class_embed.* / bbox_embed.*，避免类别数变化时报错。"""
    return {
        k: v.detach().cpu().clone() for k, v in state.items() if not k.startswith(_TIED_PREFIXES)
    }


def _load_state_into_model(config: Any, state: Mapping[str, Any]) -> Any:
    """用 from_pretrained 加载权重（自动映射旧参数名）并严格校验缺失、多余与不匹配键。"""
    os.environ.setdefault("HF_HUB_OFFLINE", "1")
    from transformers import DFineForObjectDetection

    # 复制张量：from_pretrained 会直接把 state_dict 挂为模型参数，后续训练会改写它。
    cloned = {k: v.clone() for k, v in state.items()}
    model, info = DFineForObjectDetection.from_pretrained(
        None, config=config, state_dict=cloned, ignore_mismatched_sizes=True,
        output_loading_info=True,
    )
    problems = {
        "missing": sorted(info.get("missing_keys", ())),
        "unexpected": sorted(info.get("unexpected_keys", ())),
        "mismatched": sorted(
            item[0]
            for item in info.get("mismatched_keys", ())
            if not any(m in item[0] for m in _CLASS_HEAD_MARKERS)
        ),
    }
    bad = [f"{k}({len(v)}): {', '.join(v[:5])}" for k, v in problems.items() if v]
    if bad:
        raise RuntimeError(f"failed to load D-FINE weights cleanly: {'; '.join(bad)}")
    return model


def load_checkpoint(path: Path, expected_variant: str) -> dict[str, Any]:
    """安全读取 D-FINE 检查点（weights_only=True），校验格式与尺寸。"""
    validate_variant(expected_variant)
    import torch

    try:
        content = torch.load(path, map_location="cpu", weights_only=True)
    except pickle.UnpicklingError as exc:
        raise UnsafeCheckpointError(
            f"{path.name} holds something other than tensors and was not loaded"
        ) from exc
    except (RuntimeError, EOFError) as exc:
        raise ValueError(f"{path.name} is not a PyTorch checkpoint") from exc

    if (
        not isinstance(content, dict)
        or not isinstance(content.get("variant"), str)
        or not isinstance(content.get("classes"), list)
        or not isinstance(content.get("model"), dict)
    ):
        raise ValueError(
            f"{path.name} is not a D-FINE checkpoint (it may be an RF-DETR or other checkpoint)"
        )
    if content["variant"] != expected_variant:
        raise WrongVariantError(
            f"{path.name} was trained for {content['variant']}, not {expected_variant}; "
            "choose the size it was trained with"
        )
    return content


def _write_checkpoint(
    path: Path, variant: str, classes: Sequence[str], state: Mapping[str, Any]
) -> None:
    """原子写出 D-FINE 检查点（先写临时文件再改名，避免中断时留下损坏文件）。"""
    import torch

    tmp = path.with_name(f"{path.name}.tmp")
    try:
        torch.save(
            {
                "variant": variant,
                "classes": list(classes),
                "model": dict(state),
            },
            tmp,
        )
        os.replace(tmp, path)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise


def save_checkpoint(path: Path, variant: str, classes: Sequence[str], model: Any) -> None:
    """写出 D-FINE 检查点（仅张量与基本类型，去掉重复的顶层 class_embed / bbox_embed 键）。"""
    _write_checkpoint(path, variant, classes, _strip_tied_keys(model.state_dict()))


def _build_augmentation(seed: int) -> Any:
    """按固定种子构造 Albumentations 增强流水线（A.Compose 2.x 不读取全局随机种子）。"""
    os.environ.setdefault("NO_ALBUMENTATIONS_UPDATE", "1")
    import albumentations as A

    return A.Compose([getattr(A, k)(**v) for k, v in augmentation(False).items()], seed=seed)


class _CliHooks(TrainingHooks):
    """命令行训练时每轮打印一行进度；worker.py 传入自己的 hooks，不会重复打印。"""

    def __init__(self, epochs: int) -> None:
        self._epochs = epochs

    def epoch_finished(self, epoch: int, loss: float | None, val_ap50: float | None) -> None:
        loss_text = "n/a" if loss is None else f"{loss:.4f}"
        ap_text = "n/a" if val_ap50 is None else f"{val_ap50:.3f}"
        _safe_print(f"epoch {epoch}/{self._epochs}: loss {loss_text}, val AP50 {ap_text}")


def create_model(
    variant: str, num_classes: int, init: str, coco_weights: Path | None = None
) -> Any:
    """按 init（coco / random / 检查点路径）创建并初始化 DFineForObjectDetection。"""
    os.environ.setdefault("HF_HUB_OFFLINE", "1")
    from transformers import DFineForObjectDetection

    config = build_config(variant, num_classes)
    if init == "random":
        return DFineForObjectDetection(config)
    if init == "coco":
        if coco_weights is None:
            raise ValueError("--coco-weights is required when --init is coco")
        from safetensors.torch import load_file

        verified = verify_coco_weights(coco_weights, variant)
        return _load_state_into_model(config, load_file(str(verified)))
    ckpt = load_checkpoint(Path(init), variant)
    return _load_state_into_model(config, _strip_tied_keys(ckpt["model"]))


class _ImageCache:
    """把预处理并拉伸到 INPUT_SIZE x INPUT_SIZE 的 uint8 RGB 图存在工作目录文件里，按批读取。"""

    def __init__(self, path: Path, images: Sequence[LabeledImage], size: int = INPUT_SIZE) -> None:
        import numpy as np
        import torch

        self._size, self._frame_bytes, self._np = size, size * size * 3, np
        with path.open("wb") as out:
            for image in images:
                tensor = load_and_preprocess_image(image.path, size)
                rgb = (
                    (tensor * 255.0).round().clamp(0.0, 255.0).to(torch.uint8)
                    .permute(1, 2, 0).contiguous().numpy()
                )
                out.write(rgb.tobytes())
        self._fp = path.open("rb")

    def read(self, index: int) -> Any:
        self._fp.seek(index * self._frame_bytes)
        raw = self._fp.read(self._frame_bytes)
        return self._np.frombuffer(raw, dtype=self._np.uint8).reshape(
            self._size, self._size, 3
        ).copy()

    def __enter__(self) -> _ImageCache:
        return self

    def __exit__(self, *_: object) -> None:
        if not self._fp.closed:
            self._fp.close()


class _ModelEma:
    """参数与浮点缓冲（含 BatchNorm 统计量）的指数滑动平均；整数缓冲直接复制。"""

    def __init__(self, model: Any) -> None:
        self.model = copy.deepcopy(model).eval()
        for param in self.model.parameters():
            param.requires_grad_(False)
        self.updates = 0

    def update(self, model: Any) -> None:
        import torch

        self.updates += 1
        decay = EMA_MAX_DECAY * (1.0 - math.exp(-self.updates / EMA_TAU))
        with torch.no_grad():
            for dst, src in zip(self.model.parameters(), model.parameters(), strict=True):
                dst.mul_(decay).add_(src.detach(), alpha=1.0 - decay)
            for dst, src in zip(self.model.buffers(), model.buffers(), strict=True):
                val = src.detach()
                if dst.is_floating_point():
                    dst.mul_(decay).add_(val, alpha=1.0 - decay)
                else:
                    dst.copy_(val)


def _lr_factor(step: int, warmup_steps: int, total_steps: int) -> float:
    """第 1 轮线性预热到 1.0，之后余弦降到 MIN_LR_FACTOR（5%）。"""
    if step < warmup_steps:
        return (step + 1) / max(1, warmup_steps)
    progress = min(1.0, (step - warmup_steps) / max(1, total_steps - warmup_steps))
    return MIN_LR_FACTOR + (1.0 - MIN_LR_FACTOR) * 0.5 * (1.0 + math.cos(math.pi * progress))


def _make_target(image: LabeledImage, *, flip: bool, device: Any) -> dict[str, Any]:
    import torch

    if not image.objects:
        return {
            "class_labels": torch.zeros((0,), dtype=torch.long, device=device),
            "boxes": torch.zeros((0, 4), dtype=torch.float32, device=device),
        }
    boxes = [
        [1.0 - 0.5 * (o.box[0] + o.box[2]) if flip else 0.5 * (o.box[0] + o.box[2]),
         0.5 * (o.box[1] + o.box[3]), o.box[2] - o.box[0], o.box[3] - o.box[1]]
        for o in image.objects
    ]
    labels = [o.class_index for o in image.objects]
    return {
        "class_labels": torch.tensor(labels, dtype=torch.long, device=device),
        "boxes": torch.tensor(boxes, dtype=torch.float32, device=device),
    }


def _evaluate_model(
    model: Any, cache: _ImageCache, val_images: Sequence[LabeledImage], classes: Sequence[str],
    device: Any, batch_size: int,
) -> float | None:
    """用当前模型在验证集上算有目标类别的平均 AP50。"""
    import torch

    model.eval()
    matches: list[metrics.ImageMatches] = []
    with torch.no_grad():
        for start in range(0, len(val_images), batch_size):
            end = min(start + batch_size, len(val_images))
            batch = torch.stack(
                [torch.from_numpy(cache.read(i)).permute(2, 0, 1).to(torch.float32) / 255.0
                 for i in range(start, end)],
                dim=0,
            ).to(device)
            outputs = model(pixel_values=batch)
            for image, dets, labels in zip(
                val_images[start:end],
                outputs.pred_boxes.detach().cpu().tolist(),
                outputs.logits.detach().cpu().tolist(),
                strict=True,
            ):
                decoded = metrics.decode_outputs(dets, labels, classes, NUM_QUERIES)
                matches.append(metrics.match_image(image.objects, decoded))
    aps = [
        ap
        for i in range(len(classes))
        if (ap := metrics.average_precision(matches, i)) is not None
    ]
    return (sum(aps) / len(aps)) if aps else None


def _source_text(args: argparse.Namespace, num_images: int) -> str:
    if args.init == "coco":
        start = f"{COCO_WEIGHTS[args.variant][0]} (Apache-2.0, pre-trained on COCO)"
    elif args.init == "random":
        start = "random initialization"
    else:
        ckpt = Path(args.init).resolve()
        start = f"fine-tuned from {ckpt.parent.name}/{ckpt.name}"
    parts = [start, f"trained on {args.data.resolve().name} ({num_images} images)"]
    return "; ".join([*parts, args.source.strip()] if args.source.strip() else parts)


def build_model_meta(
    *, variant: str, classes: Sequence[str], name: str, license_expr: str, source: str
) -> ModelMeta:
    """构造并校验 D-FINE 的 model.json 元数据（mean 全 0、std 全 1、stretch、640×640）。"""
    validate_variant(variant)
    meta = ModelMeta(
        name=name, task="detect", architecture=variant, license=license_expr,
        input_width=INPUT_SIZE, input_height=INPUT_SIZE, input_channels=3, source=source,
        color="rgb", resize="stretch", mean=[0.0, 0.0, 0.0], std=[1.0, 1.0, 1.0],
        classes=list(classes), max_detections=NUM_QUERIES, onnx_opset=EXPECTED_OPSET,
        schema_version=SCHEMA_VERSION, evaluation_only=False,
    )
    meta.validate()
    return meta


def export_onnx(model: Any, onnx_path: Path, num_classes: int) -> None:
    """将 eval 模式的 DFineForObjectDetection 导出为单文件 opset 17 ONNX（dets、labels）。"""
    import torch

    class _ExportWrapper(torch.nn.Module):
        def __init__(self, inner: Any) -> None:
            super().__init__()
            self.inner = inner

        def forward(self, pixel_values: Any) -> tuple[Any, Any]:
            outputs = self.inner(pixel_values=pixel_values)
            # 固定输出静态形状 [1, 300, 4] / [1, 300, C]，避免 TorchScript 导出留下符号维度。
            return (
                outputs.pred_boxes.reshape(1, NUM_QUERIES, 4),
                outputs.logits.reshape(1, NUM_QUERIES, num_classes),
            )

    # 最外层包装模块也必须 .eval()：torch.onnx.export 结束时会把模型恢复到外层原始模式。
    wrapper = _ExportWrapper(model.cpu().eval()).eval()
    dummy = torch.zeros(1, 3, INPUT_SIZE, INPUT_SIZE, dtype=torch.float32)
    onnx_path.parent.mkdir(parents=True, exist_ok=True)
    with warnings.catch_warnings():
        warnings.filterwarnings("ignore", category=DeprecationWarning)
        warnings.filterwarnings("ignore", message=".*the trace.*")
        warnings.filterwarnings("ignore", message=".*Constant folding.*")
        torch.onnx.export(
            wrapper, (dummy,), str(onnx_path), input_names=["input"],
            output_names=["dets", "labels"], opset_version=EXPECTED_OPSET, dynamo=False,
        )
    inputs, outputs, default_opset = _inspect_exported_onnx(onnx_path)
    num_queries, actual_classes = validate_onnx_io(
        inputs, outputs, INPUT_SIZE, default_opset=default_opset, task="detect"
    )
    if num_queries != NUM_QUERIES or actual_classes != num_classes:
        raise ValueError(
            f"exported ONNX shape mismatch: got Q={num_queries}, C={actual_classes}, "
            f"expected Q={NUM_QUERIES}, C={num_classes}"
        )


def train(args: argparse.Namespace) -> dict[str, Any]:
    """完整流程：检查、准备数据、训练、导出、在验证集上评估、写出结果。返回报告内容。"""
    validate_args(args)
    check_output_dir(args.out)
    split = prepare_split(args.data, args.val_data, args.val_ratio, args.seed, need_polygons=False)
    return train_on(split, args, _CliHooks(args.epochs))


def train_on(split: DataSplit, args: argparse.Namespace, hooks: TrainingHooks) -> dict[str, Any]:
    """用分好的数据训练，args.data 只用来起名字；别的同 train()，args 要先过 validate_args。"""
    validate_variant(args.variant)
    classes, train_images, val_images, notes, val_source = split
    hooks.stage("prepare")
    _safe_print(format_dataset(classes, train_images, val_images))
    for note in notes:
        _safe_print(f"note: {note}")

    os.environ.setdefault("HF_HUB_OFFLINE", "1")
    import numpy as np
    import torch

    device_name = _resolve_device(args.device)
    device = torch.device(device_name)
    random.seed(args.seed)
    np.random.seed(args.seed)
    torch.manual_seed(args.seed)
    if torch.cuda.is_available():
        torch.cuda.manual_seed_all(args.seed)
    rng = random.Random(args.seed)

    work_dir = args.out.resolve() / WORK_DIR_NAME
    work_dir.mkdir(parents=True)
    train_bin = work_dir / "train_images.bin"
    val_bin = work_dir / "val_images.bin"
    checkpoint = work_dir / "checkpoint.pth"
    train_cache: _ImageCache | None = None
    val_cache: _ImageCache | None = None
    try:
        model = create_model(args.variant, len(classes), args.init, args.coco_weights).to(device)
        ema = _ModelEma(model)
        aug_pipe = _build_augmentation(args.seed)
        train_cache = _ImageCache(train_bin, train_images, INPUT_SIZE)
        val_cache = _ImageCache(val_bin, val_images, INPUT_SIZE)
    except BaseException:
        if train_cache is not None:
            train_cache.__exit__(None, None, None)
        if val_cache is not None:
            val_cache.__exit__(None, None, None)
        shutil.rmtree(work_dir, ignore_errors=True)
        raise

    backbone_params = [
        p
        for n, p in model.named_parameters()
        if p.requires_grad and n.startswith("model.backbone.")
    ]
    other_params = [
        p
        for n, p in model.named_parameters()
        if p.requires_grad and not n.startswith("model.backbone.")
    ]
    optimizer = torch.optim.AdamW(
        [{"params": backbone_params, "lr": args.lr}, {"params": other_params, "lr": args.lr * 2.0}],
        weight_decay=WEIGHT_DECAY,
    )
    base_lrs = (args.lr, args.lr * 2.0)
    batch_size = min(args.batch_size, len(train_images))
    batches_per_epoch = math.ceil(len(train_images) / batch_size)
    total_steps, warmup_steps = args.epochs * batches_per_epoch, batches_per_epoch

    hooks.stage("train")
    start = time.perf_counter()
    global_step = finished_epochs = 0
    best_score, best_state, stopped = -1.0, None, False
    try:
        with train_cache, val_cache:
            for epoch in range(1, args.epochs + 1):
                model.train()
                order = list(range(len(train_images)))
                rng.shuffle(order)
                loss_sum, batches_done = 0.0, 0
                for batch_idx in range(batches_per_epoch):
                    indices = order[batch_idx * batch_size : (batch_idx + 1) * batch_size]
                    batch_tensors, batch_targets = [], []
                    for idx in indices:
                        img_u8 = train_cache.read(idx)
                        flipped = (not args.no_flip) and (rng.random() < 0.5)
                        if flipped:
                            img_u8 = np.ascontiguousarray(img_u8[:, ::-1, :])
                        img_u8 = aug_pipe(image=img_u8)["image"]
                        batch_tensors.append(
                            torch.from_numpy(img_u8).permute(2, 0, 1).to(torch.float32) / 255.0
                        )
                        batch_targets.append(
                            _make_target(train_images[idx], flip=flipped, device=device)
                        )
                    factor = _lr_factor(global_step, warmup_steps, total_steps)
                    for group, base_lr in zip(optimizer.param_groups, base_lrs, strict=True):
                        group["lr"] = base_lr * factor
                    optimizer.zero_grad(set_to_none=True)
                    loss = model(
                        pixel_values=torch.stack(batch_tensors, dim=0).to(device),
                        labels=batch_targets,
                    ).loss
                    loss_val = float(loss.detach().item())
                    if not math.isfinite(loss_val):
                        raise RuntimeError(
                            f"non-finite loss ({loss_val}) at epoch {epoch}, step {global_step + 1}"
                        )
                    loss.backward()
                    torch.nn.utils.clip_grad_norm_(model.parameters(), GRAD_CLIP_NORM)
                    optimizer.step()
                    ema.update(model)
                    global_step += 1
                    batches_done += 1
                    loss_sum += loss_val
                    hooks.training(epoch, args.epochs, batches_done / batches_per_epoch)
                    if hooks.should_stop():
                        stopped = True
                        break
                avg_loss = loss_sum / batches_done if batches_done > 0 else None
                val_ap50 = _evaluate_model(
                    ema.model, val_cache, val_images, classes, device, max(1, args.batch_size)
                )
                finished_epochs += 1
                hooks.epoch_finished(epoch, avg_loss, val_ap50)
                score = -1.0 if val_ap50 is None else val_ap50
                if best_state is None or score >= best_score:
                    best_score, best_state = score, _strip_tied_keys(ema.model.state_dict())
                    _write_checkpoint(checkpoint, args.variant, classes, best_state)
                if stopped:
                    break
    except BaseException:
        # 两个 .bin 在 with 退出时已关闭（Windows 上关闭后才能删除）；还没存出检查点就清掉空目录。
        train_bin.unlink(missing_ok=True)
        val_bin.unlink(missing_ok=True)
        if not checkpoint.exists():
            shutil.rmtree(work_dir, ignore_errors=True)
        raise
    else:
        train_bin.unlink(missing_ok=True)
        val_bin.unlink(missing_ok=True)
    seconds = time.perf_counter() - start
    assert best_state is not None

    hooks.stage("export")
    best_model = _load_state_into_model(build_config(args.variant, len(classes)), best_state)
    export_dir = work_dir / "export"
    export_dir.mkdir(parents=True)
    export_onnx(best_model, export_dir / "model.onnx", len(classes))
    meta = build_model_meta(
        variant=args.variant,
        classes=classes,
        name=args.name or f"{args.variant}-{args.data.resolve().name}",
        license_expr=args.license_expr,
        source=_source_text(args, len(train_images)),
    )
    meta.save(export_dir / "model.json")

    hooks.stage("evaluate")
    report = {
        "model": meta.name,
        "variant": args.variant,
        "init": args.init,
        "versions": {p: importlib_metadata.version(p) for p in ("transformers", "torch")},
        "device": device_name,
        "epochs": args.epochs,
        "finished_epochs": finished_epochs,
        "batch_size": args.batch_size,
        "lr": args.lr,
        "seed": args.seed,
        "train_images": len(train_images),
        "val_images": len(val_images),
        "train_seconds": round(seconds, 1),
        "notes": notes,
        **build_report(
            classes, val_images, evaluate_onnx(export_dir, meta, val_images), val_source
        ),
    }
    (export_dir / "train_report.json").write_text(
        json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
    )
    shutil.copyfile(checkpoint, export_dir / "checkpoint.pth")
    args.out.mkdir(parents=True, exist_ok=True)
    for name in OUTPUT_FILES:
        shutil.move(str(export_dir / name), str(args.out / name))
    shutil.rmtree(work_dir, ignore_errors=True)
    return report


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="python3 -m oi_tools.train_dfine",
        description="用自己标好的图片训练 D-FINE 目标检测模型，并导出 model.onnx 和 model.json",
    )
    p.add_argument("--data", required=True, type=Path, help="数据集目录（COCO JSON 或 YOLO txt）")
    p.add_argument("--variant", required=True, help="模型尺寸：d-fine-nano 或 d-fine-small")
    p.add_argument("--out", required=True, type=Path, help="输出目录（已有结果时报错不覆盖）")
    p.add_argument("--val-data", type=Path, default=None, help="单独的验证集目录（默认自动划分）")
    p.add_argument("--val-ratio", type=float, default=0.2, help="自动划分时验证集的比例")
    p.add_argument("--init", default="coco", help="初始权重：coco（默认）、random 或检查点")
    p.add_argument("--coco-weights", type=Path, default=None, help="本机 COCO 权重（coco 必填）")
    p.add_argument("--epochs", type=int, default=100, help="训练轮数（默认 100）")
    p.add_argument("--batch-size", type=int, default=8, help="批大小（默认 8）")
    p.add_argument("--lr", type=float, default=1e-4, help="骨干学习率，其余为 2 倍（默认 1e-4）")
    p.add_argument("--no-flip", action="store_true", help="不做左右翻转（零件分左右时用）")
    p.add_argument("--seed", type=int, default=0, help="随机种子（默认 0）")
    p.add_argument("--device", choices=DEVICES, default="auto", help="训练设备（默认自动选）")
    p.add_argument("--name", default=None, help="模型名（默认 <尺寸>-<数据集目录名>）")
    p.add_argument("--license", dest="license_expr", default=None, help="SPDX 许可证（检查点必填）")
    p.add_argument("--source", default="", help="附加的来源说明，写进 model.json 的 source")
    return p


def main(argv: Sequence[str] | None = None) -> int:
    _configure_console_streams()
    args = build_arg_parser().parse_args(argv)
    try:
        report = train(args)
    except Exception as exc:
        _safe_print(f"error: {exc}", file=sys.stderr)
        if (args.out / WORK_DIR_NAME).is_dir():
            _safe_print(f"training files are kept in {args.out / WORK_DIR_NAME}", file=sys.stderr)
        return 1
    _safe_print(format_summary(report, args.out))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
