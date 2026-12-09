# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""oi_tools.export_rfdetr 的纯函数与命令行检查测试（不依赖 rfdetr / torch / onnx）。"""
from __future__ import annotations

import subprocess
import sys
from dataclasses import asdict
from pathlib import Path

import pytest

from oi_tools import export_rfdetr as exp
from oi_tools.export_rfdetr import (
    TensorSpec,
    build_class_slots,
    build_model_meta,
    check_output_dir,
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
        if key in ("name", "source"):
            continue
        assert got[key] == want[key], f"mismatch on field {key}"
    assert meta.name == "custom-demo"
    assert (
        "rfdetr 1.13.1" in meta.source
        and "medium" in meta.source
        and "local test" in meta.source
    )

    # 官方权重默认名和许可证。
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

    # 自定义检查点默认取文件名作 name，必须提供 license。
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
