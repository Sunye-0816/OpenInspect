# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""将 RF-DETR 检测与分割模型导出为 model.onnx 和 model.json。

支持 Apache-2.0 许可的 4 个检测尺寸（nano / small / medium / large）和 6 个分割尺寸
（seg-nano / seg-small / seg-medium / seg-large / seg-xlarge / seg-2xlarge）。
检测的 atto / femto / pico / xlarge / 2xlarge 为 PML 付费许可，不允许使用；分割的
seg-xlarge / seg-2xlarge 在 rfdetr 主包里为 Apache-2.0，可以使用。
rfdetr / torch / onnx 均在函数内部按需导入，未安装时仍可导入本模块并运行单元测试。
"""
from __future__ import annotations

import argparse
import pickle
import shutil
import sys
import tempfile
import warnings
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from importlib import metadata as importlib_metadata
from pathlib import Path
from typing import Any

from oi_tools.model_meta import SCHEMA_VERSION, ModelMeta

# 允许导出的 Apache-2.0 检测尺寸：(rfdetr 类名, 固定输入分辨率 R)。
DETECT_VARIANTS: dict[str, tuple[str, int]] = {
    "nano": ("RFDETRNano", 384),
    "small": ("RFDETRSmall", 512),
    "medium": ("RFDETRMedium", 576),
    "large": ("RFDETRLarge", 704),
}

# 允许导出的 Apache-2.0 分割尺寸：(rfdetr 类名, 固定输入分辨率 R)；掩膜尺寸固定为 M = R / 4。
SEG_VARIANTS: dict[str, tuple[str, int]] = {
    "seg-nano": ("RFDETRSegNano", 312),
    "seg-small": ("RFDETRSegSmall", 384),
    "seg-medium": ("RFDETRSegMedium", 432),
    "seg-large": ("RFDETRSegLarge", 504),
    "seg-xlarge": ("RFDETRSegXLarge", 624),
    "seg-2xlarge": ("RFDETRSeg2XLarge", 768),
}

# 所有允许导出的 Apache-2.0 尺寸（检测 + 分割）。
VARIANTS: dict[str, tuple[str, int]] = {**DETECT_VARIANTS, **SEG_VARIANTS}

# 明确排除的 PML 付费许可检测尺寸（注意分割的 seg-xlarge / seg-2xlarge 是 Apache-2.0）。
PML_VARIANTS: frozenset[str] = frozenset({"atto", "femto", "pico", "xlarge", "2xlarge"})

EXPECTED_OPSET = 17
OFFICIAL_SOURCE_NOTICE = "development and testing only, do not ship"


@dataclass(frozen=True)
class TensorSpec:
    """描述单个 ONNX 输入或输出张量的纯 Python 结构，不依赖 onnx 库。"""

    name: str
    dtype: str
    shape: tuple[int | str | None, ...]


def validate_variant(variant: str) -> tuple[str, int]:
    """校验 RF-DETR 尺寸名，返回 (rfdetr 类名, 分辨率 R)。不支持或为 PML 尺寸时抛 ValueError。"""
    if not isinstance(variant, str) or not variant:
        raise ValueError(
            "variant must not be empty; supported Apache-2.0 variants: " + ", ".join(VARIANTS)
        )
    if variant in PML_VARIANTS or variant.lower() in PML_VARIANTS:
        raise ValueError(
            f"variant {variant!r} is under the paid PML license and is excluded by OpenInspect "
            f"(supported Apache-2.0 variants: {', '.join(VARIANTS)})"
        )
    if variant not in VARIANTS:
        raise ValueError(
            f"unsupported variant {variant!r}; supported Apache-2.0 variants: "
            + ", ".join(VARIANTS)
        )
    return VARIANTS[variant]


def task_for_variant(variant: str) -> str:
    """返回已校验尺寸名对应的任务类型（'detect' 或 'segment'）。"""
    validate_variant(variant)
    return "segment" if variant in SEG_VARIANTS else "detect"


def build_class_slots(class_id_to_name: Mapping[int, str], num_classes: int) -> list[str]:
    """把类别槽位映射转成长度为 num_classes 的列表，未使用的槽位填空字符串。"""
    if not isinstance(num_classes, int) or isinstance(num_classes, bool) or num_classes <= 0:
        raise ValueError(f"num_classes must be a positive integer, got {num_classes!r}")
    slots = [""] * num_classes
    for slot_id, class_name in class_id_to_name.items():
        if not isinstance(slot_id, int) or isinstance(slot_id, bool):
            raise ValueError(f"class slot id must be an integer, got {slot_id!r}")
        if not 0 <= slot_id < num_classes:
            raise ValueError(
                f"class slot id {slot_id} out of range for num_classes={num_classes}"
            )
        if not isinstance(class_name, str):
            raise ValueError(f"class name for slot {slot_id} must be a string, got {class_name!r}")
        slots[slot_id] = class_name
    if not any(slots):
        raise ValueError("class slot mapping contains no non-empty class names")
    return slots


def _require_static_float32_shape(spec: TensorSpec, expected_rank: int) -> list[int]:
    if spec.dtype != "float32":
        raise ValueError(f"tensor {spec.name!r} must be float32, got {spec.dtype!r}")
    if len(spec.shape) != expected_rank:
        raise ValueError(
            f"tensor {spec.name!r} must have rank {expected_rank}, got shape {list(spec.shape)}"
        )
    dims: list[int] = []
    for dim in spec.shape:
        if not isinstance(dim, int) or isinstance(dim, bool) or dim <= 0:
            raise ValueError(
                f"tensor {spec.name!r} must have static positive dimensions, "
                f"got shape {list(spec.shape)}"
            )
        dims.append(dim)
    return dims


def validate_onnx_io(
    inputs: Sequence[TensorSpec],
    outputs: Sequence[TensorSpec],
    expected_resolution: int,
    default_opset: int = EXPECTED_OPSET,
    *,
    task: str = "detect",
) -> tuple[int, int]:
    """检查导出的 ONNX 模型默认 opset 与输入输出张量规格，返回 (Q, C)。

    task='detect' 要求恰好两个输出（dets、labels）；task='segment' 要求恰好三个输出
    （dets、labels、masks），且 masks 为 float32 [1, Q, M, M]、M = R / 4。
    """
    if task not in ("detect", "segment"):
        raise ValueError(f"unsupported task {task!r} (expected 'detect' or 'segment')")
    if default_opset != EXPECTED_OPSET:
        raise ValueError(f"expected default ONNX opset {EXPECTED_OPSET}, got {default_opset}")

    if len(inputs) != 1:
        raise ValueError(f"expected exactly 1 input ('input'), got {len(inputs)}")
    inp = inputs[0]
    if inp.name != "input":
        raise ValueError(f"expected input name 'input', got {inp.name!r}")
    in_shape = _require_static_float32_shape(inp, 4)
    expected_in_shape = [1, 3, expected_resolution, expected_resolution]
    if in_shape != expected_in_shape:
        raise ValueError(f"expected input shape {expected_in_shape}, got {in_shape}")

    by_name = {o.name: o for o in outputs}
    if task == "detect":
        if len(outputs) != 2:
            raise ValueError(
                f"expected exactly 2 outputs ('dets', 'labels'), got {[o.name for o in outputs]}"
            )
        if set(by_name) != {"dets", "labels"}:
            raise ValueError(
                f"expected outputs 'dets' and 'labels', got {[o.name for o in outputs]}"
            )
    else:
        if expected_resolution % 4 != 0:
            raise ValueError(
                f"segmentation input resolution R must be divisible by 4, got {expected_resolution}"
            )
        if len(outputs) != 3:
            raise ValueError(
                "expected exactly 3 outputs ('dets', 'labels', 'masks'), "
                f"got {[o.name for o in outputs]}"
            )
        if set(by_name) != {"dets", "labels", "masks"}:
            raise ValueError(
                "expected outputs 'dets', 'labels' and 'masks', "
                f"got {[o.name for o in outputs]}"
            )

    dets_shape = _require_static_float32_shape(by_name["dets"], 3)
    labels_shape = _require_static_float32_shape(by_name["labels"], 3)
    if dets_shape[0] != 1 or labels_shape[0] != 1:
        raise ValueError(
            f"expected batch size 1 for outputs, got dets={dets_shape}, labels={labels_shape}"
        )
    if dets_shape[2] != 4:
        raise ValueError(f"output 'dets' last dimension must be 4, got {dets_shape[2]}")
    if dets_shape[1] != labels_shape[1]:
        raise ValueError(
            f"query count Q mismatch between dets ({dets_shape[1]}) and labels ({labels_shape[1]})"
        )

    if task == "segment":
        masks_shape = _require_static_float32_shape(by_name["masks"], 4)
        if masks_shape[0] != 1:
            raise ValueError(f"expected batch size 1 for output 'masks', got {masks_shape}")
        if masks_shape[1] != dets_shape[1]:
            raise ValueError(
                f"query count Q mismatch between dets ({dets_shape[1]}) "
                f"and masks ({masks_shape[1]})"
            )
        expected_mask = expected_resolution // 4
        if masks_shape[2] != expected_mask or masks_shape[3] != expected_mask:
            raise ValueError(
                f"output 'masks' spatial shape must be [{expected_mask}, {expected_mask}] "
                f"(R / 4 for R={expected_resolution}), got {masks_shape[2:]}"
            )

    return dets_shape[1], labels_shape[2]


def build_source_description(
    variant: str,
    rfdetr_version: str,
    checkpoint: str | Path | None = None,
    extra_source: str = "",
    evaluation_only: bool = False,
) -> str:
    """生成写入 model.json 的 source 字段，注明 rfdetr 版本、权重来源和附加说明。"""
    if checkpoint is None:
        parts = [f"rfdetr {rfdetr_version} official {variant} COCO weights"]
    else:
        parts = [f"rfdetr {rfdetr_version} checkpoint {Path(checkpoint).name}"]
    if extra := extra_source.strip():
        parts.append(extra)
    if checkpoint is None or evaluation_only:
        parts.append(OFFICIAL_SOURCE_NOTICE)
    return "; ".join(parts)


def build_model_meta(
    *,
    variant: str,
    classes: Sequence[str],
    mean: Sequence[float],
    std: Sequence[float],
    max_detections: int,
    name: str | None = None,
    license_expr: str | None = None,
    checkpoint: str | Path | None = None,
    rfdetr_version: str = "unknown",
    extra_source: str = "",
    evaluation_only: bool = False,
) -> ModelMeta:
    """根据导出结果构造并校验 ModelMeta。官方权重（checkpoint 为空）总是只能测试。"""
    _, resolution = validate_variant(variant)
    task = task_for_variant(variant)
    if checkpoint is None:
        if license_expr is not None:
            raise ValueError("--license is only for --checkpoint")
        resolved_license = "Apache-2.0"
        resolved_name = name if name else f"rf-detr-{variant}-coco"
    else:
        if not license_expr:
            raise ValueError("license is required when exporting from a custom checkpoint")
        resolved_license = license_expr
        ckpt_path = Path(checkpoint)
        resolved_name = name if name else (ckpt_path.stem or ckpt_path.name)

    meta = ModelMeta(
        name=resolved_name,
        task=task,
        architecture=f"rf-detr-{variant}",
        license=resolved_license,
        input_width=resolution,
        input_height=resolution,
        input_channels=3,
        source=build_source_description(
            variant, rfdetr_version, checkpoint, extra_source, evaluation_only
        ),
        color="rgb",
        resize="stretch",
        mean=[float(v) for v in mean],
        std=[float(v) for v in std],
        classes=list(classes),
        max_detections=int(max_detections),
        onnx_opset=EXPECTED_OPSET,
        schema_version=SCHEMA_VERSION,
        evaluation_only=evaluation_only or checkpoint is None,
    )
    meta.validate()
    return meta


def check_output_dir(out_dir: Path) -> None:
    """确保输出目录未包含已有 model.onnx 或 model.json，避免意外覆盖。"""
    if out_dir.exists() and not out_dir.is_dir():
        raise FileExistsError(f"output path exists and is not a directory: {out_dir}")
    for filename in ("model.onnx", "model.json"):
        target = out_dir / filename
        if target.exists():
            raise FileExistsError(f"refusing to overwrite existing file: {target}")


def _onnx_elem_type_name(elem_type: int) -> str:
    import onnx

    mapping = {
        onnx.TensorProto.FLOAT: "float32",
        onnx.TensorProto.FLOAT16: "float16",
        onnx.TensorProto.DOUBLE: "float64",
        onnx.TensorProto.INT8: "int8",
        onnx.TensorProto.UINT8: "uint8",
        onnx.TensorProto.INT16: "int16",
        onnx.TensorProto.UINT16: "uint16",
        onnx.TensorProto.INT32: "int32",
        onnx.TensorProto.INT64: "int64",
        onnx.TensorProto.BOOL: "bool",
        onnx.TensorProto.STRING: "string",
        onnx.TensorProto.BFLOAT16: "bfloat16",
    }
    return mapping.get(elem_type, f"onnx_type_{elem_type}")


def _extract_tensor_specs(value_infos: Sequence[object]) -> list[TensorSpec]:
    specs: list[TensorSpec] = []
    for vi in value_infos:
        tensor_type = vi.type.tensor_type  # type: ignore[attr-defined]
        dtype = _onnx_elem_type_name(tensor_type.elem_type)
        dims: list[int | str | None] = []
        for dim in tensor_type.shape.dim:
            if dim.HasField("dim_param") and dim.dim_param:
                dims.append(dim.dim_param)
            elif dim.HasField("dim_value"):
                dims.append(int(dim.dim_value))
            else:
                dims.append(None)
        specs.append(TensorSpec(name=vi.name, dtype=dtype, shape=tuple(dims)))  # type: ignore[attr-defined]
    return specs


def _inspect_exported_onnx(onnx_path: Path) -> tuple[list[TensorSpec], list[TensorSpec], int]:
    """加载并校验导出的 ONNX 文件，返回 (inputs, outputs, default_opset)。"""
    import onnx

    # 通过 Python 读字节再交给 onnx 校验和解析，避免 Windows 上 C++ 路径接口遇到中文路径失败，
    # 同时保证文件句柄立刻关闭，后续跨盘移动和清理临时目录不会出现文件占用。
    raw = onnx_path.read_bytes()
    model = onnx.load_from_string(raw)

    for init in model.graph.initializer:
        if init.data_location == onnx.TensorProto.EXTERNAL:
            raise ValueError(
                f"exported ONNX model uses external data for initializer {init.name!r}, "
                "which is not supported"
            )

    onnx.checker.check_model(raw)

    default_opsets = [
        int(opset.version)
        for opset in model.opset_import
        if opset.domain in ("", "ai.onnx")
    ]
    if len(default_opsets) != 1:
        raise ValueError(f"expected single default ONNX opset import, got {default_opsets}")

    initializer_names = {init.name for init in model.graph.initializer}
    graph_inputs = [vi for vi in model.graph.input if vi.name not in initializer_names]
    inputs = _extract_tensor_specs(graph_inputs)
    outputs = _extract_tensor_specs(list(model.graph.output))
    return inputs, outputs, default_opsets[0]


def _find_exported_onnx(tmp_dir: Path) -> Path:
    """确认临时目录内正好只有一个 .onnx 文件，没有外部数据或多余文件。"""
    files = sorted(p for p in tmp_dir.rglob("*") if p.is_file())
    onnx_files = [p for p in files if p.suffix == ".onnx"]
    if len(onnx_files) != 1:
        raise RuntimeError(
            f"expected exactly 1 .onnx file in export temp dir, found {[p.name for p in files]}"
        )
    onnx_file = onnx_files[0]
    extra_files = [p for p in files if p != onnx_file]
    if extra_files:
        raise RuntimeError(
            "exported ONNX model produced unexpected extra/external data file(s): "
            f"{[p.name for p in extra_files]}"
        )
    return onnx_file


def _rfdetr_version() -> str:
    try:
        return importlib_metadata.version("rfdetr")
    except importlib_metadata.PackageNotFoundError:
        import rfdetr

        return str(getattr(rfdetr, "__version__", "unknown"))


def _configure_console_streams(streams: Sequence[object] | None = None) -> None:
    """将输出流的错误处理设为 replace，保留原有编码（避免 Windows 重定向中文乱码或报编码错）。"""
    targets = (sys.stdout, sys.stderr) if streams is None else streams
    for stream in targets:
        reconfigure = getattr(stream, "reconfigure", None)
        if not callable(reconfigure):
            continue
        try:
            # Windows 交互控制台（Python 3.6+）本身用 UTF-8，重定向或管道时使用系统代码页
            # （中文 Windows 为 cp936），PowerShell 5.1 也按该代码页解码，因此不能改 encoding；
            # 只把 errors 设为 replace，英文系统代码页（如 cp1252）下也不抛 UnicodeEncodeError。
            reconfigure(errors="replace")
        except (OSError, ValueError):
            pass


def _safe_print(text: str, *, file: Any | None = None) -> None:
    """打印文本；当目标流编码不支持其中字符时回退为替换字符，避免导出成功后因打印崩溃。"""
    stream = sys.stdout if file is None else file
    try:
        print(text, file=stream)
    except UnicodeEncodeError:
        encoding = getattr(stream, "encoding", None) or "ascii"
        safe_text = text.encode(encoding, errors="replace").decode(encoding, errors="replace")
        print(safe_text, file=stream)


class WrongVariantError(ValueError):
    """检查点不是这个尺寸的模型。"""


class UnsafeCheckpointError(ValueError):
    """检查点里有张量以外的 Python 对象：读它等于运行别人的代码，不读。"""


def checkpoint_input_size(checkpoint: Path) -> int | None:
    """检查点是给多大的输入训练的，从骨干的 patch 大小和位置编码的格数算；看不出来时为 None。"""
    import types

    import torch

    try:
        # 旧版 rfdetr 存的参数是 Namespace，里面只有数字和文字。
        with torch.serialization.safe_globals([argparse.Namespace, types.SimpleNamespace]):
            content = torch.load(checkpoint, map_location="cpu", weights_only=True)
    except pickle.UnpicklingError as exc:
        raise UnsafeCheckpointError(
            f"{checkpoint.name} holds something other than tensors and was not loaded"
        ) from exc
    except (RuntimeError, EOFError) as exc:
        raise ValueError(f"{checkpoint.name} is not a PyTorch checkpoint") from exc
    state = None
    if isinstance(content, dict):
        state = content.get("model", content.get("state_dict"))
    if not isinstance(state, dict):
        raise ValueError(f"{checkpoint.name} is not an RF-DETR checkpoint")
    shapes = {name: tuple(value.shape) for name, value in state.items()}
    patch = _shape_of(shapes, "embeddings.patch_embeddings.projection.weight")
    positions = _shape_of(shapes, "embeddings.position_embeddings")
    if patch is None or positions is None:
        return None
    return round((positions[1] - 1) ** 0.5) * patch[-1]


def _shape_of(shapes: Mapping[str, tuple[int, ...]], suffix: str) -> tuple[int, ...] | None:
    return next((shape for name, shape in shapes.items() if name.endswith(suffix)), None)


def check_checkpoint_size(checkpoint: Path, variant: str) -> None:
    """检查点不是这个尺寸的模型时抛 WrongVariantError。

    rfdetr 自己只查 patch 大小，同一种任务的别的尺寸照样装进去：位置编码插值，多出来的解码层留着随机
    参数，导出的模型看着正常，结果全是错的。检测 nano 和分割 seg-small 的输入都是 384，但 patch 大小
    不同，rfdetr 会报错。
    """
    _, expected = validate_variant(variant)
    actual = checkpoint_input_size(checkpoint)
    if actual is not None and actual != expected:
        raise WrongVariantError(
            f"{checkpoint.name} was trained for {actual}x{actual} input, "
            f"but {variant} takes {expected}x{expected}; choose the size it was trained with"
        )


def export_rfdetr(
    *,
    variant: str,
    out_dir: Path,
    checkpoint: Path | None = None,
    license_expr: str | None = None,
    name: str | None = None,
    extra_source: str = "",
    evaluation_only: bool = False,
) -> ModelMeta:
    """执行 RF-DETR ONNX 导出并写出 model.onnx 与 model.json。

    evaluation_only：checkpoint 其实是官方权重，转出的模型只能测试。
    """
    class_name, resolution = validate_variant(variant)
    task = task_for_variant(variant)
    if checkpoint is None and license_expr is not None:
        raise ValueError("--license is only for --checkpoint")
    if checkpoint is not None and not license_expr:
        raise ValueError("--license is required when --checkpoint is specified")
    if checkpoint is not None and not checkpoint.is_file():
        raise FileNotFoundError(f"checkpoint file not found: {checkpoint}")
    check_output_dir(out_dir)

    import rfdetr
    from rfdetr.utilities.class_names import prediction_labels

    model_cls = getattr(rfdetr, class_name)
    if checkpoint is not None:
        # 传绝对路径，避免 rfdetr 把不含目录名的相对文件名当成缓存目录里的官方权重名。
        model = model_cls(pretrain_weights=str(checkpoint.resolve()))
    else:
        model = model_cls()

    with tempfile.TemporaryDirectory(prefix="oi_rfdetr_export_") as tmp:
        tmp_dir = Path(tmp)
        with warnings.catch_warnings():
            # 输入尺寸本来就是固定的，几十条“跟踪时当成常量”的警告只会盖住有用的日志。
            warnings.filterwarnings("ignore", message=".* the trace")
            model.export(
                format="onnx",
                output_dir=str(tmp_dir),
                output_name="model",
                opset_version=EXPECTED_OPSET,
                batch_size=1,
                dynamic_batch=False,
                verbose=False,
            )
        exported_onnx = _find_exported_onnx(tmp_dir)
        inputs, outputs, default_opset = _inspect_exported_onnx(exported_onnx)
        num_queries, num_classes = validate_onnx_io(
            inputs, outputs, resolution, default_opset=default_opset, task=task
        )

        labels = prediction_labels(model)
        classes = build_class_slots(labels.class_id_to_name, num_classes)
        num_select = int(model.model.args.num_select)

        meta = build_model_meta(
            variant=variant,
            classes=classes,
            mean=model.means,
            std=model.stds,
            max_detections=num_select,
            name=name,
            license_expr=license_expr,
            checkpoint=checkpoint,
            rfdetr_version=_rfdetr_version(),
            extra_source=extra_source,
            evaluation_only=evaluation_only,
        )

        staged_json = tmp_dir / "model.json"
        meta.save(staged_json)
        reloaded = ModelMeta.load(staged_json)

        existed_before = out_dir.exists()
        check_output_dir(out_dir)
        out_dir.mkdir(parents=True, exist_ok=True)
        target_onnx = out_dir / "model.onnx"
        target_json = out_dir / "model.json"
        try:
            shutil.move(str(exported_onnx), str(target_onnx))
            shutil.move(str(staged_json), str(target_json))
        except BaseException:
            for target in (target_onnx, target_json):
                try:
                    target.unlink(missing_ok=True)
                except OSError:
                    pass
            if not existed_before:
                try:
                    out_dir.rmdir()
                except OSError:
                    pass
            raise

    non_empty_classes = sum(1 for c in reloaded.classes if c)
    outputs_desc = f"dets [1, {num_queries}, 4], labels [1, {num_queries}, {num_classes}]"
    if task == "segment":
        mask_size = resolution // 4
        outputs_desc += f", masks [1, {num_queries}, {mask_size}, {mask_size}]"
    _safe_print(
        f"exported {reloaded.architecture} -> {out_dir}\n"
        f"  input: 1x3x{reloaded.input_height}x{reloaded.input_width} (float32, {reloaded.color})\n"
        f"  outputs: {outputs_desc}\n"
        f"  classes: {non_empty_classes} non-empty / {num_classes} slot(s)"
    )
    return reloaded


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="python3 -m oi_tools.export_rfdetr",
        description="导出 Apache-2.0 许可的 RF-DETR 检测与分割模型为 model.onnx 和 model.json。",
    )
    parser.add_argument(
        "--variant",
        required=True,
        help=(
            "模型尺寸：检测（nano / small / medium / large）或分割"
            "（seg-nano / seg-small / seg-medium / seg-large / seg-xlarge / seg-2xlarge），"
            "仅支持 Apache-2.0 尺寸"
        ),
    )
    parser.add_argument(
        "--out",
        required=True,
        type=Path,
        help="输出目录（不存在则创建，已有 model.onnx 或 model.json 时报错不覆盖）",
    )
    parser.add_argument(
        "--checkpoint",
        type=Path,
        default=None,
        help="自训练检查点路径；不指定时使用官方 COCO 权重",
    )
    parser.add_argument(
        "--license",
        dest="license_expr",
        default=None,
        help="权重 SPDX 许可证表达式（仅用于 --checkpoint 且必填；官方权重固定为 Apache-2.0）",
    )
    parser.add_argument(
        "--name",
        default=None,
        help="模型名称（默认：官方权重为 rf-detr-<variant>-coco，自训练取检查点文件名）",
    )
    parser.add_argument(
        "--source",
        default="",
        help="附加的权重来源说明，拼入 model.json 的 source 字段",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    _configure_console_streams()
    parser = build_arg_parser()
    args = parser.parse_args(argv)
    if args.checkpoint is None and args.license_expr is not None:
        parser.error("--license is only for --checkpoint")
    if args.checkpoint is not None and not args.license_expr:
        parser.error("--license is required when --checkpoint is specified")
    try:
        if args.checkpoint is not None and args.checkpoint.is_file():
            check_checkpoint_size(args.checkpoint, args.variant)
        export_rfdetr(
            variant=args.variant,
            out_dir=args.out,
            checkpoint=args.checkpoint,
            license_expr=args.license_expr,
            name=args.name,
            extra_source=args.source,
        )
    except Exception as exc:
        _safe_print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
