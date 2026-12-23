# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""oi_tools.export_rfdetr 的纯函数与命令行检查测试（不依赖 rfdetr / torch / onnx）。"""
from __future__ import annotations

import argparse
import errno
import io
import os
import shutil
import subprocess
import sys
import types
from dataclasses import asdict
from pathlib import Path

import pytest

from oi_tools import export_rfdetr as exp
from oi_tools.export_rfdetr import (
    SEG_VARIANTS,
    TensorSpec,
    UnsafeCheckpointError,
    WrongVariantError,
    build_class_slots,
    build_model_meta,
    check_checkpoint_size,
    check_output_dir,
    task_for_variant,
    validate_onnx_io,
    validate_variant,
)
from oi_tools.model_meta import ModelMeta

SAMPLE = (
    Path(__file__).resolve().parents[2]
    / "tests"
    / "data"
    / "model_meta"
    / "rf-detr-medium-coco.json"
)


def test_import_without_optional_dependencies() -> None:
    """没装 rfdetr / torch / onnx 时也能导入 export_rfdetr（阻断这三个包后子进程导入仍成功）。"""
    code = (
        "import sys; "
        "sys.modules['rfdetr'] = None; "
        "sys.modules['torch'] = None; "
        "sys.modules['onnx'] = None; "
        "import oi_tools.export_rfdetr as m; "
        "assert 'medium' in m.VARIANTS"
    )
    proc = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, check=False)
    assert proc.returncode == 0, proc.stderr


@pytest.mark.parametrize(
    ("variant", "expected_cls", "expected_res"),
    [
        ("nano", "RFDETRNano", 384),
        ("small", "RFDETRSmall", 512),
        ("medium", "RFDETRMedium", 576),
        ("large", "RFDETRLarge", 704),
    ],
)
def test_validate_variant_supported(variant: str, expected_cls: str, expected_res: int) -> None:
    assert validate_variant(variant) == (expected_cls, expected_res)


@pytest.mark.parametrize("variant", ["atto", "femto", "pico", "xlarge", "2xlarge"])
def test_validate_variant_rejects_pml(variant: str) -> None:
    with pytest.raises(ValueError, match="PML"):
        validate_variant(variant)


@pytest.mark.parametrize("variant", ["base", "", "medium-seg", "Medium"])
def test_validate_variant_rejects_unsupported(variant: str) -> None:
    with pytest.raises(ValueError):
        validate_variant(variant)


def test_build_class_slots_coco_matches_sample() -> None:
    sample = ModelMeta.load(SAMPLE)
    # 模拟 rfdetr 的 COCO 类别映射：只含 1~90 中的 80 个非空类别，有空号，不含槽位 0。
    coco_mapping = {idx: name for idx, name in enumerate(sample.classes) if name}
    assert len(coco_mapping) == 80
    assert 0 not in coco_mapping
    assert 12 not in coco_mapping
    assert build_class_slots(coco_mapping, 91) == sample.classes


def test_build_class_slots_custom_and_errors() -> None:
    assert build_class_slots({0: "cat", 1: "dog"}, 3) == ["cat", "dog", ""]

    with pytest.raises(ValueError, match="out of range"):
        build_class_slots({0: "cat", 3: "dog"}, 3)
    with pytest.raises(ValueError, match="out of range"):
        build_class_slots({-1: "cat"}, 3)
    with pytest.raises(ValueError, match="no non-empty class names"):
        build_class_slots({}, 3)
    with pytest.raises(ValueError, match="no non-empty class names"):
        build_class_slots({0: "", 1: ""}, 3)


def _valid_io(
    res: int = 576, q: int = 300, c: int = 91
) -> tuple[list[TensorSpec], list[TensorSpec]]:
    inputs = [TensorSpec("input", "float32", (1, 3, res, res))]
    outputs = [
        TensorSpec("dets", "float32", (1, q, 4)),
        TensorSpec("labels", "float32", (1, q, c)),
    ]
    return inputs, outputs


def test_validate_onnx_io_ok() -> None:
    inputs, outputs = _valid_io(576, 300, 91)
    assert validate_onnx_io(inputs, outputs, 576) == (300, 91)
    # 输出顺序互换同样合法。
    assert validate_onnx_io(inputs, list(reversed(outputs)), 576) == (300, 91)


def test_validate_onnx_io_rejects_bad_specs() -> None:
    inputs, outputs = _valid_io(576, 300, 91)

    # 输入名不对。
    with pytest.raises(ValueError, match="input name"):
        validate_onnx_io([TensorSpec("images", "float32", (1, 3, 576, 576))], outputs, 576)
    # 输出名不对。
    with pytest.raises(ValueError, match="outputs 'dets' and 'labels'"):
        validate_onnx_io(
            inputs,
            [TensorSpec("boxes", "float32", (1, 300, 4)), outputs[1]],
            576,
        )
    # 多一个输出。
    with pytest.raises(ValueError, match="exactly 2 outputs"):
        validate_onnx_io(
            inputs,
            [*outputs, TensorSpec("masks", "float32", (1, 300, 144, 144))],
            576,
        )
    # 动态维度（字符串 / None / -1）。
    with pytest.raises(ValueError, match="static positive"):
        validate_onnx_io([TensorSpec("input", "float32", ("batch", 3, 576, 576))], outputs, 576)
    with pytest.raises(ValueError, match="static positive"):
        validate_onnx_io(inputs, [TensorSpec("dets", "float32", (1, None, 4)), outputs[1]], 576)
    with pytest.raises(ValueError, match="static positive"):
        validate_onnx_io(inputs, [TensorSpec("dets", "float32", (1, -1, 4)), outputs[1]], 576)
    # dets 最后一维不是 4。
    with pytest.raises(ValueError, match="last dimension must be 4"):
        validate_onnx_io(inputs, [TensorSpec("dets", "float32", (1, 300, 5)), outputs[1]], 576)
    # 两个输出的 Q 不同。
    with pytest.raises(ValueError, match="query count Q mismatch"):
        validate_onnx_io(
            inputs,
            [
                TensorSpec("dets", "float32", (1, 300, 4)),
                TensorSpec("labels", "float32", (1, 200, 91)),
            ],
            576,
        )
    # R 和尺寸不符。
    with pytest.raises(ValueError, match="expected input shape"):
        validate_onnx_io([TensorSpec("input", "float32", (1, 3, 512, 512))], outputs, 576)
    # 不是 float32。
    with pytest.raises(ValueError, match="must be float32"):
        validate_onnx_io([TensorSpec("input", "float16", (1, 3, 576, 576))], outputs, 576)
    with pytest.raises(ValueError, match="must be float32"):
        validate_onnx_io(
            inputs,
            [outputs[0], TensorSpec("labels", "int64", (1, 300, 91))],
            576,
        )
    # 默认域 opset 不是 17。
    with pytest.raises(ValueError, match="opset 17"):
        validate_onnx_io(inputs, outputs, 576, default_opset=16)


def test_build_model_meta_matches_sample_except_name_and_source() -> None:
    sample = ModelMeta.load(SAMPLE)
    meta = build_model_meta(
        variant="medium",
        classes=sample.classes,
        mean=[0.485, 0.456, 0.406],
        std=[0.229, 0.224, 0.225],
        max_detections=300,
        name="custom-demo",
        rfdetr_version="1.13.1",
        extra_source="local test",
    )
    meta.validate()
    got = asdict(meta)
    want = asdict(sample)
    for key in want:
        if key in ("name", "source", "evaluation_only"):
            continue
        assert got[key] == want[key], f"mismatch on field {key}"
    assert meta.name == "custom-demo" and meta.evaluation_only
    assert (
        "rfdetr 1.13.1" in meta.source
        and "medium" in meta.source
        and "local test" in meta.source
        and meta.source.endswith("development and testing only, do not ship")
    )

    # 官方权重默认名、固定许可证与 source 末尾的开发测试声明。
    official = build_model_meta(
        variant="medium",
        classes=sample.classes,
        mean=[0.485, 0.456, 0.406],
        std=[0.229, 0.224, 0.225],
        max_detections=300,
        rfdetr_version="1.13.1",
    )
    assert official.name == "rf-detr-medium-coco"
    assert official.license == "Apache-2.0"
    assert official.source.endswith("development and testing only, do not ship")

    # 官方权重不许传 --license / license_expr 覆盖。
    with pytest.raises(ValueError, match="--license is only for --checkpoint"):
        build_model_meta(
            variant="medium",
            classes=sample.classes,
            mean=[0.485, 0.456, 0.406],
            std=[0.229, 0.224, 0.225],
            max_detections=300,
            license_expr="MIT",
        )

    # 自定义检查点默认取文件名作 name，必须提供 license，不附加官方权重声明。
    ckpt_meta = build_model_meta(
        variant="small",
        classes=["scratch", "dent", ""],
        mean=[0.485, 0.456, 0.406],
        std=[0.229, 0.224, 0.225],
        max_detections=300,
        license_expr="Apache-2.0",
        checkpoint=Path("/tmp/parts_best.pth"),
        rfdetr_version="1.13.1",
        extra_source="自训 1200 张",
    )
    assert ckpt_meta.name == "parts_best"
    assert ckpt_meta.architecture == "rf-detr-small"
    assert (ckpt_meta.input_width, ckpt_meta.input_height) == (512, 512)
    assert "parts_best.pth" in ckpt_meta.source and "自训 1200 张" in ckpt_meta.source
    assert "development and testing only" not in ckpt_meta.source

    with pytest.raises(ValueError, match="license is required"):
        build_model_meta(
            variant="small",
            classes=["scratch"],
            mean=[0.485, 0.456, 0.406],
            std=[0.229, 0.224, 0.225],
            max_detections=300,
            checkpoint=Path("best.pth"),
        )


def test_cli_checkpoint_requires_license(tmp_path: Path) -> None:
    ckpt = tmp_path / "best.pth"
    ckpt.write_bytes(b"placeholder")
    out_dir = tmp_path / "out"
    proc = subprocess.run(
        [
            sys.executable,
            "-m",
            "oi_tools.export_rfdetr",
            "--variant",
            "small",
            "--checkpoint",
            str(ckpt),
            "--out",
            str(out_dir),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 2
    assert "--license" in proc.stderr


def test_cli_refuses_to_overwrite_existing_output(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    out_dir = tmp_path / "existing"
    out_dir.mkdir()
    (out_dir / "model.json").write_text("{}", encoding="utf-8")

    with pytest.raises(FileExistsError, match="model.json"):
        check_output_dir(out_dir)

    rc = exp.main(["--variant", "medium", "--out", str(out_dir)])
    assert rc == 1
    captured = capsys.readouterr()
    assert "model.json" in captured.err

    # 已有 model.onnx 时同样拒绝覆盖。
    out_onnx = tmp_path / "existing_onnx"
    out_onnx.mkdir()
    (out_onnx / "model.onnx").write_bytes(b"")
    rc = exp.main(["--variant", "medium", "--out", str(out_onnx)])
    assert rc == 1
    captured = capsys.readouterr()
    assert "model.onnx" in captured.err


def test_official_weights_reject_license_override(tmp_path: Path) -> None:
    out_dir = tmp_path / "out"
    with pytest.raises(ValueError, match="--license is only for --checkpoint"):
        exp.export_rfdetr(variant="medium", out_dir=out_dir, license_expr="MIT")

    proc = subprocess.run(
        [
            sys.executable,
            "-m",
            "oi_tools.export_rfdetr",
            "--variant",
            "medium",
            "--license",
            "MIT",
            "--out",
            str(out_dir),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 2
    assert "--license is only for --checkpoint" in proc.stderr


def _install_fake_rfdetr(monkeypatch: pytest.MonkeyPatch) -> None:
    """注入不依赖真实 rfdetr / torch / onnx 的最小假模块，用于测试导出原子性。"""

    class FakeModel:
        means = [0.485, 0.456, 0.406]
        stds = [0.229, 0.224, 0.225]

        def __init__(self, pretrain_weights: str | None = None) -> None:
            self.pretrain_weights = pretrain_weights
            self.model = types.SimpleNamespace(args=types.SimpleNamespace(num_select=300))

        def export(
            self,
            *,
            output_dir: str,
            output_name: str,
            **_kwargs: object,
        ) -> None:
            (Path(output_dir) / f"{output_name}.onnx").write_bytes(b"fake-onnx-bytes")

    fake_rfdetr = types.ModuleType("rfdetr")
    fake_rfdetr.RFDETRMedium = FakeModel  # type: ignore[attr-defined]
    fake_utilities = types.ModuleType("rfdetr.utilities")
    fake_class_names = types.ModuleType("rfdetr.utilities.class_names")
    fake_class_names.prediction_labels = lambda _model: types.SimpleNamespace(  # type: ignore[attr-defined]
        class_id_to_name={1: "person"}
    )

    monkeypatch.setitem(sys.modules, "rfdetr", fake_rfdetr)
    monkeypatch.setitem(sys.modules, "rfdetr.utilities", fake_utilities)
    monkeypatch.setitem(sys.modules, "rfdetr.utilities.class_names", fake_class_names)
    inputs, outputs = _valid_io(576, 300, 91)
    monkeypatch.setattr(exp, "_inspect_exported_onnx", lambda _p: (inputs, outputs, 17))
    monkeypatch.setattr(exp, "_rfdetr_version", lambda: "1.13.1")


def test_export_failure_leaves_no_partial_files(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    _install_fake_rfdetr(monkeypatch)

    # 1. ModelMeta.save 失败时，输出目录不留下 model.onnx 或 model.json。
    out_save_fail = tmp_path / "save_fail"
    out_save_fail.mkdir()

    def _fail_save(self: ModelMeta, path: Path) -> None:
        raise OSError("simulated save failure")

    monkeypatch.setattr(ModelMeta, "save", _fail_save)
    with pytest.raises(OSError, match="simulated save failure"):
        exp.export_rfdetr(variant="medium", out_dir=out_save_fail)
    assert list(out_save_fail.iterdir()) == []


def test_export_move_failure_rolls_back_moved_file(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    _install_fake_rfdetr(monkeypatch)

    # 2. 第一个文件移过去后、第二个文件移动失败时，删掉已移过去的文件，不留半成品。
    out_move_fail = tmp_path / "move_fail"
    real_move = shutil.move
    move_calls = 0

    def _fail_second_move(src: str, dst: str) -> str:
        nonlocal move_calls
        move_calls += 1
        if move_calls == 2:
            raise OSError("simulated move failure")
        return real_move(src, dst)

    monkeypatch.setattr(exp.shutil, "move", _fail_second_move)
    with pytest.raises(OSError, match="simulated move failure"):
        exp.export_rfdetr(variant="medium", out_dir=out_move_fail)
    assert not (out_move_fail / "model.onnx").exists()
    assert not (out_move_fail / "model.json").exists()
    assert not out_move_fail.exists()

    # 3. 恢复正常移动后，同一输出目录可以正常导出成功。
    monkeypatch.setattr(exp.shutil, "move", real_move)
    reloaded = exp.export_rfdetr(variant="medium", out_dir=out_move_fail)
    assert (out_move_fail / "model.onnx").is_file()
    assert (out_move_fail / "model.json").is_file()
    assert reloaded.license == "Apache-2.0"
    assert reloaded.source.endswith("development and testing only, do not ship")


# ---------- RF-DETR-Seg 分割导出测试（任务 027） ----------


@pytest.mark.parametrize(
    ("variant", "expected_cls", "expected_res", "expected_q", "expected_m"),
    [
        ("seg-nano", "RFDETRSegNano", 312, 100, 78),
        ("seg-small", "RFDETRSegSmall", 384, 100, 96),
        ("seg-medium", "RFDETRSegMedium", 432, 200, 108),
        ("seg-large", "RFDETRSegLarge", 504, 200, 126),
        ("seg-xlarge", "RFDETRSegXLarge", 624, 300, 156),
        ("seg-2xlarge", "RFDETRSeg2XLarge", 768, 300, 192),
    ],
)
def test_seg_variants_and_valid_io(
    variant: str, expected_cls: str, expected_res: int, expected_q: int, expected_m: int
) -> None:
    assert validate_variant(variant) == (expected_cls, expected_res)
    assert task_for_variant(variant) == "segment"
    assert expected_res // 4 == expected_m

    inputs = [TensorSpec("input", "float32", (1, 3, expected_res, expected_res))]
    outputs = [
        TensorSpec("dets", "float32", (1, expected_q, 4)),
        TensorSpec("labels", "float32", (1, expected_q, 91)),
        TensorSpec("masks", "float32", (1, expected_q, expected_m, expected_m)),
    ]
    assert validate_onnx_io(inputs, outputs, expected_res, task="segment") == (expected_q, 91)
    assert validate_onnx_io(inputs, list(reversed(outputs)), expected_res, task="segment") == (
        expected_q,
        91,
    )


def test_variant_error_lists_seg_and_distinguishes_pml_xlarge() -> None:
    for det_v in ("nano", "small", "medium", "large"):
        assert task_for_variant(det_v) == "detect"

    # 检测的 xlarge / 2xlarge 仍因 PML 拒绝，且报错里列出分割的可用名字。
    for pml in ("xlarge", "2xlarge", "XLarge", "2XLarge"):
        with pytest.raises(ValueError, match="PML") as exc_info:
            validate_variant(pml)
        msg = str(exc_info.value)
        assert "seg-xlarge" in msg and "seg-2xlarge" in msg

    # 未知分割名同样拒绝并列出可用名字。
    for bad in ("seg-atto", "seg-base", "Seg-Nano"):
        with pytest.raises(ValueError, match="unsupported variant") as exc_info:
            validate_variant(bad)
        assert "seg-medium" in str(exc_info.value)


def test_validate_onnx_io_segment_rejects_bad_masks() -> None:
    inputs = [TensorSpec("input", "float32", (1, 3, 432, 432))]
    dets = TensorSpec("dets", "float32", (1, 200, 4))
    labels = TensorSpec("labels", "float32", (1, 200, 91))
    masks = TensorSpec("masks", "float32", (1, 200, 108, 108))

    # 分割模型缺少 masks。
    with pytest.raises(ValueError, match="exactly 3 outputs"):
        validate_onnx_io(inputs, [dets, labels], 432, task="segment")
    # 第三个输出名字不对。
    with pytest.raises(ValueError, match="'dets', 'labels' and 'masks'"):
        validate_onnx_io(
            inputs,
            [dets, labels, TensorSpec("pred_masks", "float32", (1, 200, 108, 108))],
            432,
            task="segment",
        )
    # 多出第四个输出。
    with pytest.raises(ValueError, match="exactly 3 outputs"):
        validate_onnx_io(
            inputs,
            [dets, labels, masks, TensorSpec("extra", "float32", (1,))],
            432,
            task="segment",
        )
    # masks 类型不是 float32。
    with pytest.raises(ValueError, match="must be float32"):
        validate_onnx_io(
            inputs,
            [dets, labels, TensorSpec("masks", "float16", (1, 200, 108, 108))],
            432,
            task="segment",
        )
    # masks 维数不是 4。
    with pytest.raises(ValueError, match="must have rank 4"):
        validate_onnx_io(
            inputs,
            [dets, labels, TensorSpec("masks", "float32", (1, 200, 108))],
            432,
            task="segment",
        )
    # masks 含动态维。
    with pytest.raises(ValueError, match="static positive"):
        validate_onnx_io(
            inputs,
            [dets, labels, TensorSpec("masks", "float32", (1, 200, None, 108))],
            432,
            task="segment",
        )
    # masks batch 不是 1。
    with pytest.raises(ValueError, match="batch size 1"):
        validate_onnx_io(
            inputs,
            [dets, labels, TensorSpec("masks", "float32", (2, 200, 108, 108))],
            432,
            task="segment",
        )
    # masks 的 Q 与 dets 不一致。
    with pytest.raises(ValueError, match="query count Q mismatch"):
        validate_onnx_io(
            inputs,
            [dets, labels, TensorSpec("masks", "float32", (1, 100, 108, 108))],
            432,
            task="segment",
        )
    # masks 空间尺寸 M 不等于 R / 4（或非方阵）。
    with pytest.raises(ValueError, match="spatial shape"):
        validate_onnx_io(
            inputs,
            [dets, labels, TensorSpec("masks", "float32", (1, 200, 96, 96))],
            432,
            task="segment",
        )
    with pytest.raises(ValueError, match="spatial shape"):
        validate_onnx_io(
            inputs,
            [dets, labels, TensorSpec("masks", "float32", (1, 200, 108, 104))],
            432,
            task="segment",
        )


def test_build_model_meta_segment() -> None:
    sample = ModelMeta.load(SAMPLE)
    official = build_model_meta(
        variant="seg-medium",
        classes=sample.classes,
        mean=[0.485, 0.456, 0.406],
        std=[0.229, 0.224, 0.225],
        max_detections=200,
        rfdetr_version="1.13.2",
    )
    official.validate()
    assert official.task == "segment"
    assert official.architecture == "rf-detr-seg-medium"
    assert official.name == "rf-detr-seg-medium-coco"
    assert (official.input_width, official.input_height) == (432, 432)
    assert official.max_detections == 200
    assert official.license == "Apache-2.0"
    assert official.source.endswith("development and testing only, do not ship")

    custom = build_model_meta(
        variant="seg-small",
        classes=["scratch", "dent", ""],
        mean=[0.485, 0.456, 0.406],
        std=[0.229, 0.224, 0.225],
        max_detections=100,
        license_expr="Apache-2.0",
        checkpoint=Path("/tmp/best.pth"),
        rfdetr_version="1.13.2",
    )
    custom.validate()
    assert custom.task == "segment"
    assert custom.architecture == "rf-detr-seg-small"
    assert custom.name == "best"
    assert (custom.input_width, custom.input_height) == (384, 384)
    assert "development and testing only" not in custom.source


def test_export_rfdetr_segment_prints_mask_shape(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    class FakeSegModel:
        means = [0.485, 0.456, 0.406]
        stds = [0.229, 0.224, 0.225]

        def __init__(self, pretrain_weights: str | None = None) -> None:
            self.pretrain_weights = pretrain_weights
            self.model = types.SimpleNamespace(args=types.SimpleNamespace(num_select=200))

        def export(self, *, output_dir: str, output_name: str, **_kwargs: object) -> None:
            (Path(output_dir) / f"{output_name}.onnx").write_bytes(b"fake-seg-onnx")

    fake_rfdetr = types.ModuleType("rfdetr")
    fake_rfdetr.RFDETRSegMedium = FakeSegModel  # type: ignore[attr-defined]
    fake_utilities = types.ModuleType("rfdetr.utilities")
    fake_class_names = types.ModuleType("rfdetr.utilities.class_names")
    fake_class_names.prediction_labels = lambda _model: types.SimpleNamespace(  # type: ignore[attr-defined]
        class_id_to_name={1: "person"}
    )
    monkeypatch.setitem(sys.modules, "rfdetr", fake_rfdetr)
    monkeypatch.setitem(sys.modules, "rfdetr.utilities", fake_utilities)
    monkeypatch.setitem(sys.modules, "rfdetr.utilities.class_names", fake_class_names)

    seg_in = [TensorSpec("input", "float32", (1, 3, 432, 432))]
    seg_out = [
        TensorSpec("dets", "float32", (1, 200, 4)),
        TensorSpec("labels", "float32", (1, 200, 91)),
        TensorSpec("masks", "float32", (1, 200, 108, 108)),
    ]
    monkeypatch.setattr(exp, "_inspect_exported_onnx", lambda _p: (seg_in, seg_out, 17))
    monkeypatch.setattr(exp, "_rfdetr_version", lambda: "1.13.2")

    ckpt = tmp_path / "random-seg-medium.pth"
    ckpt.write_bytes(b"placeholder")
    out_dir = tmp_path / "seg_out"
    reloaded = exp.export_rfdetr(
        variant="seg-medium",
        out_dir=out_dir,
        checkpoint=ckpt,
        license_expr="Apache-2.0",
    )
    assert reloaded.task == "segment"
    assert reloaded.architecture == "rf-detr-seg-medium"
    assert reloaded.max_detections == 200
    assert (out_dir / "model.onnx").is_file()
    assert (out_dir / "model.json").is_file()
    captured = capsys.readouterr()
    assert "masks [1, 200, 108, 108]" in captured.out


def test_export_chinese_paths_and_cross_drive_move(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    """覆盖 Windows 典型场景：中文目录/文件名、相对检查点路径、临时目录与输出目录跨盘移动。"""
    seen_pretrain: list[str | None] = []

    class FakeSegNano:
        means = [0.485, 0.456, 0.406]
        stds = [0.229, 0.224, 0.225]

        def __init__(self, pretrain_weights: str | None = None) -> None:
            seen_pretrain.append(pretrain_weights)
            self.model = types.SimpleNamespace(args=types.SimpleNamespace(num_select=100))

        def export(self, *, output_dir: str, output_name: str, **_kwargs: object) -> None:
            (Path(output_dir) / f"{output_name}.onnx").write_bytes(b"fake-seg-nano-bytes")

    fake_rfdetr = types.ModuleType("rfdetr")
    fake_rfdetr.RFDETRSegNano = FakeSegNano  # type: ignore[attr-defined]
    fake_utilities = types.ModuleType("rfdetr.utilities")
    fake_class_names = types.ModuleType("rfdetr.utilities.class_names")
    fake_class_names.prediction_labels = lambda _model: types.SimpleNamespace(  # type: ignore[attr-defined]
        class_id_to_name={0: "划痕", 1: "凹坑"}
    )
    monkeypatch.setitem(sys.modules, "rfdetr", fake_rfdetr)
    monkeypatch.setitem(sys.modules, "rfdetr.utilities", fake_utilities)
    monkeypatch.setitem(sys.modules, "rfdetr.utilities.class_names", fake_class_names)

    seg_in = [TensorSpec("input", "float32", (1, 3, 312, 312))]
    seg_out = [
        TensorSpec("dets", "float32", (1, 100, 4)),
        TensorSpec("labels", "float32", (1, 100, 3)),
        TensorSpec("masks", "float32", (1, 100, 78, 78)),
    ]
    monkeypatch.setattr(exp, "_inspect_exported_onnx", lambda _p: (seg_in, seg_out, 17))
    monkeypatch.setattr(exp, "_rfdetr_version", lambda: "1.13.2")

    # 模拟 os.rename 跨盘返回 EXDEV，验证 shutil.move 回退到复制+删除后正常完成。
    exdev_hits = 0

    def _fail_rename_exdev(_src: object, _dst: object) -> None:
        nonlocal exdev_hits
        exdev_hits += 1
        raise OSError(errno.EXDEV, "Invalid cross-device link")

    monkeypatch.setattr(os, "rename", _fail_rename_exdev)

    work_dir = tmp_path / "中文工作目录"
    work_dir.mkdir()
    ckpt = work_dir / "自训分割权重.pth"
    ckpt.write_bytes(b"placeholder")
    monkeypatch.chdir(work_dir)

    out_dir = tmp_path / "目标盘模拟" / "中文模型目录" / "分割模型"
    reloaded = exp.export_rfdetr(
        variant="seg-nano",
        out_dir=out_dir,
        checkpoint=Path("自训分割权重.pth"),
        license_expr="Apache-2.0",
        name="产线分割模型",
        extra_source="工控机导出测试",
    )

    assert exdev_hits == 2
    assert seen_pretrain == [str(ckpt.resolve())]
    assert (out_dir / "model.onnx").read_bytes() == b"fake-seg-nano-bytes"
    assert (out_dir / "model.json").is_file()
    loaded = ModelMeta.load(out_dir / "model.json")
    assert loaded == reloaded
    assert loaded.name == "产线分割模型"
    assert loaded.classes == ["划痕", "凹坑", ""]
    assert "自训分割权重.pth" in loaded.source and "工控机导出测试" in loaded.source
    captured = capsys.readouterr()
    assert "中文模型目录" in captured.out
    assert "masks [1, 100, 78, 78]" in captured.out


def test_inspect_exported_onnx_reads_bytes_for_chinese_path(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """验证 _inspect_exported_onnx 经由字节而非文件路径调用 onnx，兼容 Windows 中文路径。"""
    checked_args: list[object] = []
    loaded_args: list[object] = []

    class FakeDim:
        def __init__(self, value: int) -> None:
            self.dim_value = value

        def HasField(self, name: str) -> bool:
            return name == "dim_value"

    def _make_vi(name: str, elem_type: int, dims: list[int]) -> object:
        shape = types.SimpleNamespace(dim=[FakeDim(d) for d in dims])
        tensor_type = types.SimpleNamespace(elem_type=elem_type, shape=shape)
        return types.SimpleNamespace(name=name, type=types.SimpleNamespace(tensor_type=tensor_type))

    fake_model = types.SimpleNamespace(
        graph=types.SimpleNamespace(
            initializer=[],
            input=[_make_vi("input", 1, [1, 3, 312, 312])],
            output=[
                _make_vi("dets", 1, [1, 100, 4]),
                _make_vi("labels", 1, [1, 100, 91]),
                _make_vi("masks", 1, [1, 100, 78, 78]),
            ],
        ),
        opset_import=[types.SimpleNamespace(domain="", version=17)],
    )

    fake_onnx = types.ModuleType("onnx")
    fake_onnx.TensorProto = types.SimpleNamespace(  # type: ignore[attr-defined]
        FLOAT=1,
        FLOAT16=10,
        DOUBLE=11,
        INT8=3,
        UINT8=2,
        INT16=5,
        UINT16=4,
        INT32=6,
        INT64=7,
        BOOL=9,
        STRING=8,
        BFLOAT16=16,
        EXTERNAL=1,
    )

    def _load_from_string(data: bytes) -> object:
        assert isinstance(data, bytes)
        loaded_args.append(data)
        return fake_model

    def _check_model(data: object) -> None:
        assert isinstance(data, bytes)
        checked_args.append(data)

    fake_onnx.load_from_string = _load_from_string  # type: ignore[attr-defined]
    fake_onnx.checker = types.SimpleNamespace(check_model=_check_model)  # type: ignore[attr-defined]
    monkeypatch.setitem(sys.modules, "onnx", fake_onnx)

    cn_dir = tmp_path / "中文临时目录"
    cn_dir.mkdir()
    onnx_file = cn_dir / "model.onnx"
    onnx_file.write_bytes(b"fake-onnx-protobuf")

    inputs, outputs, opset = exp._inspect_exported_onnx(onnx_file)
    assert loaded_args == [b"fake-onnx-protobuf"]
    assert checked_args == [b"fake-onnx-protobuf"]
    assert opset == 17
    assert validate_onnx_io(inputs, outputs, 312, default_opset=opset, task="segment") == (100, 91)


def test_console_encoding_handles_chinese_on_narrow_streams() -> None:
    """验证只改 errors='replace'、保留原有编码：cp936 正确写出中文，cp1252/ascii 不抛编码错。"""
    # 中文 Windows 重定向/管道常用 cp936：编码保持不变，中文原样按 cp936 写出不乱码。
    gbk_buf = io.BytesIO()
    gbk_stream = io.TextIOWrapper(gbk_buf, encoding="cp936", errors="strict")
    exp._configure_console_streams([gbk_stream])
    assert gbk_stream.encoding.lower() == "cp936"
    exp._safe_print("导出成功 -> D:\\中文目录\\模型", file=gbk_stream)
    gbk_stream.flush()
    assert gbk_buf.getvalue().decode("cp936").strip() == "导出成功 -> D:\\中文目录\\模型"

    # 英文 Windows 代码页 cp1252：编码保持不变，无法编码的中文替换为 '?' 且不抛 UnicodeEncodeError。
    cp1252_buf = io.BytesIO()
    cp1252_stream = io.TextIOWrapper(cp1252_buf, encoding="cp1252", errors="strict")
    exp._configure_console_streams([cp1252_stream])
    assert cp1252_stream.encoding.lower() == "cp1252"
    exp._safe_print("exported -> D:\\中文目录\\model", file=cp1252_stream)
    cp1252_stream.flush()
    decoded_cp1252 = cp1252_buf.getvalue().decode("cp1252").strip()
    assert decoded_cp1252.startswith("exported -> D:\\") and decoded_cp1252.endswith("\\model")

    # 若流未调用 _configure_console_streams 且仍为 ascii/strict，_safe_print 也不抛错。
    ascii_buf = io.BytesIO()
    ascii_stream = io.TextIOWrapper(ascii_buf, encoding="ascii", errors="strict")
    exp._safe_print("exported -> D:\\中文目录\\model", file=ascii_stream)
    ascii_stream.flush()
    assert "exported -> D:\\" in ascii_buf.getvalue().decode("ascii")

    # 子进程在 PYTHONIOENCODING=cp936 下打印中文 --help：不报错且输出按 cp936 原样解码为中文。
    env_gbk = os.environ.copy()
    env_gbk.pop("PYTHONUTF8", None)
    env_gbk["PYTHONIOENCODING"] = "cp936"
    proc_gbk = subprocess.run(
        [sys.executable, "-m", "oi_tools.export_rfdetr", "--help"],
        capture_output=True,
        env=env_gbk,
        check=False,
    )
    assert proc_gbk.returncode == 0, proc_gbk.stderr.decode("cp936", errors="replace")
    help_gbk = proc_gbk.stdout.decode("cp936")
    assert "导出 Apache-2.0 许可的 RF-DETR 检测与分割模型" in help_gbk
    assert "seg-2xlarge" in help_gbk

    # 子进程在 PYTHONIOENCODING=cp1252 下打印中文 --help：不抛 UnicodeEncodeError，正常退出。
    env_1252 = os.environ.copy()
    env_1252.pop("PYTHONUTF8", None)
    env_1252["PYTHONIOENCODING"] = "cp1252"
    proc_1252 = subprocess.run(
        [sys.executable, "-m", "oi_tools.export_rfdetr", "--help"],
        capture_output=True,
        env=env_1252,
        check=False,
    )
    assert proc_1252.returncode == 0, proc_1252.stderr.decode("cp1252", errors="replace")
    help_1252 = proc_1252.stdout.decode("cp1252")
    assert "--variant" in help_1252 and "seg-2xlarge" in help_1252


def test_official_weights_given_as_a_checkpoint() -> None:
    meta = build_model_meta(
        variant="nano",
        classes=["person"],
        mean=[0.485, 0.456, 0.406],
        std=[0.229, 0.224, 0.225],
        max_detections=300,
        license_expr="Apache-2.0",
        checkpoint="weights/rf-detr-nano.pth",
        extra_source="https://github.com/roboflow/rf-detr",
        evaluation_only=True,
    )
    assert meta.evaluation_only
    assert meta.source.endswith("roboflow/rf-detr; development and testing only, do not ship")


def _save_checkpoint(path: Path, patch: int, grid: int, **more: object) -> Path:
    torch = pytest.importorskip("torch")
    prefix = "backbone.0.encoder.encoder.embeddings."
    state = {
        prefix + "patch_embeddings.projection.weight": torch.zeros(8, 3, patch, patch),
        prefix + "position_embeddings": torch.zeros(1, 1 + grid * grid, 8),
    }
    torch.save({"model": state, **more}, path)
    return path


def test_checkpoint_of_another_size_is_refused(tmp_path: Path) -> None:
    args = argparse.Namespace(epochs=3)  # 旧版 rfdetr 这样存参数
    nano = _save_checkpoint(tmp_path / "零件.pth", patch=16, grid=24, args=args)
    check_checkpoint_size(nano, "nano")
    with pytest.raises(WrongVariantError, match="384x384 input, but small takes 512x512"):
        check_checkpoint_size(nano, "small")
    for variant, (_, size) in SEG_VARIANTS.items():
        check_checkpoint_size(_save_checkpoint(tmp_path / "a.pth", 12, size // 12), variant)


def test_checkpoint_with_code_is_refused(tmp_path: Path) -> None:
    ran = tmp_path / "ran"

    class Evil:
        def __reduce__(self) -> tuple[object, tuple[str]]:
            return os.mkdir, (str(ran),)

    path = _save_checkpoint(tmp_path / "a.pth", 16, 24, extra=Evil())
    with pytest.raises(UnsafeCheckpointError):
        check_checkpoint_size(path, "nano")
    assert not ran.exists()
    path.write_bytes(b"PK not a zip")
    with pytest.raises(ValueError):
        check_checkpoint_size(path, "nano")
