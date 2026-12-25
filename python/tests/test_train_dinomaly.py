# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""oi_tools.train_dinomaly 的纯函数与参数校验测试（不依赖 anomalib / torch / onnx / numpy）。"""
from __future__ import annotations

import math
import subprocess
import sys
import types
from pathlib import Path

import pytest

from oi_tools import anomaly_common as ac
from oi_tools import train_dinomaly as td
from oi_tools.export_rfdetr import TensorSpec
from oi_tools.model_meta import SCHEMA_VERSION, ModelMeta


def test_import_without_optional_dependencies() -> None:
    """没装 anomalib / torch / onnx / numpy / cv2 时仍可导入并运行纯函数。"""
    code = "\n".join(
        [
            "import sys",
            "for mod in ('anomalib', 'torch', 'torchvision', 'onnx', 'onnxscript', "
            "'numpy', 'cv2', 'lightning'):",
            "    sys.modules[mod] = None",
            "import oi_tools.anomaly_common as ac",
            "import oi_tools.train_dinomaly as m",
            "assert 'small' in ac.ENCODERS",
            "out = ac.preprocess_pixels([[255]], 1, depth='u8')",
            "assert out == [[[1.0]], [[1.0]], [[1.0]]]",
            "m.build_arg_parser().format_help()",
        ]
    )
    proc = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, check=False)
    assert proc.returncode == 0, proc.stderr


@pytest.mark.parametrize(
    ("encoder", "expected_timm", "expected_hf"),
    [
        ("small", "vit_small_patch14_reg4_dinov2", "timm/vit_small_patch14_reg4_dinov2.lvd142m"),
        ("base", "vit_base_patch14_reg4_dinov2", "timm/vit_base_patch14_reg4_dinov2.lvd142m"),
        ("large", "vit_large_patch14_reg4_dinov2", "timm/vit_large_patch14_reg4_dinov2.lvd142m"),
    ],
)
def test_validate_encoder_supported(encoder: str, expected_timm: str, expected_hf: str) -> None:
    assert ac.validate_encoder(encoder) == (expected_timm, expected_hf)


@pytest.mark.parametrize("encoder", ["", "tiny", "giant", "Small", "vit_small_patch14_reg4_dinov2"])
def test_validate_encoder_rejects_unknown(encoder: str) -> None:
    with pytest.raises(ValueError, match="unsupported encoder"):
        ac.validate_encoder(encoder)


@pytest.mark.parametrize("size", [112, 224, 392, 518, 1008])
def test_validate_size_valid(size: int) -> None:
    assert ac.validate_size(size) == size


@pytest.mark.parametrize("size", [0, -14, 98, 113, 256, 390, 1022, True, 392.0])
def test_validate_size_invalid(size: object) -> None:
    with pytest.raises(ValueError, match="multiple of 14"):
        ac.validate_size(size)  # type: ignore[arg-type]


def test_validate_train_params_errors() -> None:
    with pytest.raises(ValueError, match="max_steps"):
        td.validate_train_params(
            encoder="small", size=392, max_steps=0, batch_size=8, val_ratio=0.2, device="auto"
        )
    with pytest.raises(ValueError, match="batch_size"):
        td.validate_train_params(
            encoder="small", size=392, max_steps=10, batch_size=0, val_ratio=0.2, device="auto"
        )
    for bad_ratio in (0.0, 1.0, -0.1, 1.2, float("nan"), True):
        with pytest.raises(ValueError, match="val_ratio"):
            td.validate_train_params(
                encoder="small",
                size=392,
                max_steps=10,
                batch_size=4,
                val_ratio=bad_ratio,  # type: ignore[arg-type]
                device="auto",
            )
    with pytest.raises(ValueError, match="unsupported device"):
        td.validate_train_params(
            encoder="small", size=392, max_steps=10, batch_size=4, val_ratio=0.2, device="tpu"
        )


def test_list_images_extensions_case_non_recursive_sorted_and_chinese(tmp_path: Path) -> None:
    img_dir = tmp_path / "良品样本_中文目录"
    img_dir.mkdir()
    # 支持的全部扩展名 + 大小写混合 + 中文文件名。
    expected_names = [
        "01_a.png",
        "02_b.PNG",
        "03_c.jpg",
        "04_d.JpEg",
        "05_e.BMP",
        "06_f.pgm",
        "07_g.PPM",
        "陶瓷_01.png",
        "陶瓷_02.JPG",
    ]
    for name in reversed(expected_names):
        (img_dir / name).write_bytes(b"stub")

    # 不支持的扩展名和子目录内的图片必须被忽略。
    (img_dir / "readme.txt").write_text("ignore", encoding="utf-8")
    (img_dir / "meta.json").write_text("{}", encoding="utf-8")
    (img_dir / "raw.tif").write_bytes(b"stub")
    sub = img_dir / "子目录"
    sub.mkdir()
    (sub / "nested.png").write_bytes(b"stub")

    found = ac.list_images(img_dir)
    assert [p.name for p in found] == sorted(expected_names)


def test_list_good_and_defect_errors_and_split(tmp_path: Path) -> None:
    # 目录不存在。
    with pytest.raises(FileNotFoundError):
        ac.list_images(tmp_path / "does_not_exist")

    # 路径不是目录。
    not_a_dir = tmp_path / "file.png"
    not_a_dir.write_bytes(b"x")
    with pytest.raises(ValueError, match="not a directory"):
        ac.list_images(not_a_dir)

    # 目录里没有受支持的图片。
    empty_dir = tmp_path / "empty"
    empty_dir.mkdir()
    (empty_dir / "note.txt").write_text("hi", encoding="utf-8")
    with pytest.raises(ValueError, match="no supported image files"):
        ac.list_images(empty_dir)

    # 良品少于 10 张报错。
    good_dir = tmp_path / "good"
    good_dir.mkdir()
    for i in range(9):
        (good_dir / f"g_{i:02d}.png").write_bytes(b"stub")
    with pytest.raises(ValueError, match="at least 10"):
        ac.list_good_and_defect_images(good_dir)

    # 补到 10 张后通过，且按固定种子划分可复现、互不重叠。
    (good_dir / "g_09.png").write_bytes(b"stub")
    good_imgs, defect_imgs = ac.list_good_and_defect_images(good_dir, None)
    assert len(good_imgs) == 10 and defect_imgs == []

    tr1, va1 = td.split_good_images(good_imgs, 0.2, seed=42)
    tr2, va2 = td.split_good_images(good_imgs, 0.2, seed=42)
    assert tr1 == tr2 and va1 == va2
    assert len(tr1) == 8 and len(va1) == 2
    assert set(tr1).isdisjoint(set(va1))
    assert sorted(tr1 + va1, key=lambda p: p.name) == good_imgs

    # 缺陷目录存在但无图片时报错。
    bad_defect_dir = tmp_path / "empty_defect"
    bad_defect_dir.mkdir()
    with pytest.raises(ValueError, match="no supported image files"):
        ac.list_good_and_defect_images(good_dir, bad_defect_dir)


def test_preprocess_pixels_depths_and_channels_no_resize() -> None:
    # 1. U8 BGR -> RGB 换算。
    bgr_u8 = [
        [(51, 102, 153), (255, 0, 51)],
        [(0, 255, 102), (102, 51, 255)],
    ]
    out_bgr = ac.preprocess_pixels(bgr_u8, 2, 2, depth="u8", color_order="bgr")
    assert len(out_bgr) == 3 and len(out_bgr[0]) == 2 and len(out_bgr[0][0]) == 2
    assert math.isclose(out_bgr[0][0][0], 153 / 255.0, abs_tol=1e-7)  # R
    assert math.isclose(out_bgr[1][0][0], 102 / 255.0, abs_tol=1e-7)  # G
    assert math.isclose(out_bgr[2][0][0], 51 / 255.0, abs_tol=1e-7)   # B
    assert math.isclose(out_bgr[0][0][1], 51 / 255.0, abs_tol=1e-7)
    assert math.isclose(out_bgr[2][0][1], 1.0, abs_tol=1e-7)

    # 2. U8 RGB 保持通道顺序。
    out_rgb = ac.preprocess_pixels(bgr_u8, 2, 2, depth="u8", color_order="rgb")
    assert math.isclose(out_rgb[0][0][0], 51 / 255.0, abs_tol=1e-7)
    assert math.isclose(out_rgb[1][0][0], 102 / 255.0, abs_tol=1e-7)
    assert math.isclose(out_rgb[2][0][0], 153 / 255.0, abs_tol=1e-7)

    # 3. U16：65535 -> 1.0，257*k 与 257*k+256 结果完全相同，256 -> 0.0；单通道复制成 3 通道。
    u16_gray = [
        [65535, 257 * 100],
        [257 * 100 + 256, 256],
    ]
    out_u16 = ac.preprocess_pixels(u16_gray, 2, 2, depth="u16")
    for c in range(3):
        assert out_u16[c][0][0] == 1.0
        assert math.isclose(out_u16[c][0][1], 100 / 255.0, abs_tol=1e-12)
        assert out_u16[c][1][0] == out_u16[c][0][1]
        assert out_u16[c][1][1] == 0.0

    # 4. 3D 单通道 [H][W][1] F32 原样复制成 3 通道。
    f32_1ch = [[(0.25,), (0.75,)]]
    out_f32 = ac.preprocess_pixels(f32_1ch, 2, 1, depth="f32")
    for c in range(3):
        assert out_f32[c][0] == [0.25, 0.75]

    # 5. 4 通道 BGRA / RGBA 去掉第 4 通道。
    bgra = [[(51, 102, 153, 200)]]
    out_bgra = ac.preprocess_pixels(bgra, 1, 1, depth="u8", color_order="bgr")
    assert math.isclose(out_bgra[0][0][0], 153 / 255.0, abs_tol=1e-7)
    assert math.isclose(out_bgra[1][0][0], 102 / 255.0, abs_tol=1e-7)
    assert math.isclose(out_bgra[2][0][0], 51 / 255.0, abs_tol=1e-7)

    rgba = [[(51, 102, 153, 12)]]
    out_rgba = ac.preprocess_pixels(rgba, 1, 1, depth="u8", color_order="rgb")
    assert math.isclose(out_rgba[0][0][0], 51 / 255.0, abs_tol=1e-7)
    assert math.isclose(out_rgba[1][0][0], 102 / 255.0, abs_tol=1e-7)
    assert math.isclose(out_rgba[2][0][0], 153 / 255.0, abs_tol=1e-7)


def test_preprocess_pixels_bilinear_resize_matches_hand_calculation() -> None:
    # 上采样 2x2 -> 4x4（像素中心对齐 align_corners=False, antialias=False）。
    # src_pos(i) = (i + 0.5) * 0.5 - 0.5 -> [-0.25, 0.25, 0.75, 1.25]，边界夹紧到 [0, 1]。
    img_2x2 = [
        [0.0, 1.0],
        [0.5, 0.5],
    ]
    out_up = ac.preprocess_pixels(img_2x2, 4, 4, depth="f32")
    expected_up = [
        [0.0, 0.25, 0.75, 1.0],
        [0.125, 0.3125, 0.6875, 0.875],
        [0.375, 0.4375, 0.5625, 0.625],
        [0.5, 0.5, 0.5, 0.5],
    ]
    for c in range(3):
        for y in range(4):
            for x in range(4):
                assert math.isclose(out_up[c][y][x], expected_up[y][x], abs_tol=1e-12)

    # 下采样 4x3 U8 BGR -> 2x2 RGB（先转浮点再双线性缩放）：
    # x: (0.5*2 - 0.5) = 0.5 -> (col0 + col1)/2；(1.5*2 - 0.5) = 2.5 -> (col2 + col3)/2
    # y: (0.5*1.5 - 0.5)=0.25 -> 0.75*r0 + 0.25*r1；(1.5*1.5 - 0.5)=1.75 -> 0.25*r1 + 0.75*r2
    # 设 B=0, G=51 (0.2), R 随位置变化。
    r_grid = [
        [0, 102, 204, 255],
        [51, 153, 51, 153],
        [255, 255, 0, 0],
    ]
    bgr_4x3 = [[(0, 51, r_grid[y][x]) for x in range(4)] for y in range(3)]
    out_down = ac.preprocess_pixels(bgr_4x3, 2, 2, depth="u8", color_order="bgr")

    # 手算 R 通道（归一化浮点后插值）：
    r_f = [[v / 255.0 for v in row] for row in r_grid]
    h0 = [0.5 * (r_f[y][0] + r_f[y][1]) for y in range(3)]
    h1 = [0.5 * (r_f[y][2] + r_f[y][3]) for y in range(3)]
    want_r = [
        [0.75 * h0[0] + 0.25 * h0[1], 0.75 * h1[0] + 0.25 * h1[1]],
        [0.25 * h0[1] + 0.75 * h0[2], 0.25 * h1[1] + 0.75 * h1[2]],
    ]
    for y in range(2):
        for x in range(2):
            assert math.isclose(out_down[0][y][x], want_r[y][x], abs_tol=1e-12)
            assert math.isclose(out_down[1][y][x], 51 / 255.0, abs_tol=1e-12)
            assert math.isclose(out_down[2][y][x], 0.0, abs_tol=1e-12)


def test_build_model_meta_defaults_and_custom(tmp_path: Path) -> None:
    meta = td.build_model_meta(
        encoder="small",
        size=392,
        onnx_opset=17,
        data_label="ceramic_good",
        anomalib_version="2.9.0",
    )
    assert meta.name == "dinomaly-small-ceramic_good"
    assert meta.task == "anomaly"
    assert meta.architecture == "dinomaly-small"
    assert meta.license == "Apache-2.0"
    assert (meta.input_width, meta.input_height, meta.input_channels) == (392, 392, 3)
    assert meta.color == "rgb"
    assert meta.resize == "stretch"
    assert meta.mean == [0.0, 0.0, 0.0]
    assert meta.std == [1.0, 1.0, 1.0]
    assert meta.classes == []
    assert meta.max_detections == 0
    assert meta.onnx_opset == 17
    assert meta.schema_version == SCHEMA_VERSION
    assert meta.source == (
        "anomalib 2.9.0 Dinomaly; encoder timm/vit_small_patch14_reg4_dinov2.lvd142m "
        "(Apache-2.0); trained on ceramic_good"
    )

    # 落盘并经 ModelMeta.load 完整回读校验。
    out_json = tmp_path / "model.json"
    meta.save(out_json)
    assert ModelMeta.load(out_json) == meta

    # 自定义 name / source / opset=18 / base 编码器。
    custom = td.build_model_meta(
        encoder="base",
        size=518,
        onnx_opset=18,
        data_label="ignored",
        anomalib_version="2.9.0",
        name="bearing-base",
        license_expr="Apache-2.0",
        source="internal bearing dataset 2026",
    )
    assert custom.name == "bearing-base"
    assert custom.architecture == "dinomaly-base"
    assert custom.onnx_opset == 18
    assert custom.source == "internal bearing dataset 2026"

    with pytest.raises(ValueError, match="opset"):
        td.build_model_meta(encoder="small", size=392, onnx_opset=16, data_label="d")
    with pytest.raises(ValueError, match="license"):
        td.build_model_meta(
            encoder="small", size=392, onnx_opset=17, data_label="d", license_expr=""
        )


def _valid_dinomaly_io(
    size: int = 392, batch: int | str | None = "batch_size"
) -> tuple[list[TensorSpec], list[TensorSpec]]:
    inputs = [TensorSpec("input", "float32", (batch, 3, size, size))]
    outputs = [
        TensorSpec("pred_score", "float32", (batch,)),
        TensorSpec("pred_label", "bool", (batch,)),
        TensorSpec("anomaly_map", "float32", (batch, 1, size, size)),
        TensorSpec("pred_mask", "bool", (batch, 1, size, size)),
    ]
    return inputs, outputs


def test_validate_onnx_io_passes_valid_specs() -> None:
    for batch in (1, -1, None, "batch_size"):
        inputs, outputs = _valid_dinomaly_io(392, batch=batch)
        ac.validate_onnx_io(inputs, outputs, 392, default_opset=17)
        ac.validate_onnx_io(inputs, list(reversed(outputs)), 392, default_opset=18)

    # 只包含 pred_score 和 anomaly_map 两个必需输出时同样合法。
    inputs, outputs = _valid_dinomaly_io(224, batch=1)
    minimal_outputs = [o for o in outputs if o.name in ("pred_score", "anomaly_map")]
    ac.validate_onnx_io(inputs, minimal_outputs, 224, default_opset=17)


def test_validate_onnx_io_rejects_invalid_specs() -> None:
    inputs, outputs = _valid_dinomaly_io(392, batch="batch")

    # opset 过低。
    with pytest.raises(ValueError, match="opset >= 17"):
        ac.validate_onnx_io(inputs, outputs, 392, default_opset=14)
    # 多于 1 个输入。
    with pytest.raises(ValueError, match="exactly 1 input"):
        ac.validate_onnx_io([*inputs, TensorSpec("extra", "float32", (1,))], outputs, 392, 17)
    # 输入名不对。
    with pytest.raises(ValueError, match="input name 'input'"):
        ac.validate_onnx_io([TensorSpec("images", "float32", (1, 3, 392, 392))], outputs, 392, 17)
    # 输入不是 float32。
    with pytest.raises(ValueError, match="must be float32"):
        ac.validate_onnx_io([TensorSpec("input", "float16", (1, 3, 392, 392))], outputs, 392, 17)
    # 批大小为静态 2 或通道/尺寸不符。
    with pytest.raises(ValueError, match="shape mismatch"):
        ac.validate_onnx_io([TensorSpec("input", "float32", (2, 3, 392, 392))], outputs, 392, 17)
    with pytest.raises(ValueError, match="shape mismatch"):
        ac.validate_onnx_io([TensorSpec("input", "float32", (1, 1, 392, 392))], outputs, 392, 17)
    with pytest.raises(ValueError, match="shape mismatch"):
        ac.validate_onnx_io([TensorSpec("input", "float32", (1, 3, 448, 448))], outputs, 392, 17)

    # 缺少 pred_score 或 anomaly_map。
    with pytest.raises(ValueError, match="pred_score"):
        ac.validate_onnx_io(inputs, [o for o in outputs if o.name != "pred_score"], 392, 17)
    with pytest.raises(ValueError, match="anomaly_map"):
        ac.validate_onnx_io(inputs, [o for o in outputs if o.name != "anomaly_map"], 392, 17)

    # pred_score 维度或类型不对。
    bad_score_2d = [
        TensorSpec("pred_score", "float32", (1, 1)),
        TensorSpec("anomaly_map", "float32", (1, 1, 392, 392)),
    ]
    with pytest.raises(ValueError, match="pred_score"):
        ac.validate_onnx_io(inputs, bad_score_2d, 392, 17)

    bad_score_dtype = [
        TensorSpec("pred_score", "float64", (1,)),
        TensorSpec("anomaly_map", "float32", (1, 1, 392, 392)),
    ]
    with pytest.raises(ValueError, match="pred_score"):
        ac.validate_onnx_io(inputs, bad_score_dtype, 392, 17)

    # anomaly_map 通道数、尺寸、维度或类型不对。
    for bad_map in (
        TensorSpec("anomaly_map", "float32", (1, 3, 392, 392)),
        TensorSpec("anomaly_map", "float32", (1, 1, 224, 224)),
        TensorSpec("anomaly_map", "float32", (1, 392, 392)),
        TensorSpec("anomaly_map", "float32", (2, 1, 392, 392)),
        TensorSpec("anomaly_map", "float16", (1, 1, 392, 392)),
    ):
        with pytest.raises(ValueError, match="anomaly_map"):
            ac.validate_onnx_io(
                inputs, [TensorSpec("pred_score", "float32", (1,)), bad_map], 392, 17
            )


def test_compute_image_metrics() -> None:
    m_perfect = ac.compute_image_metrics([0, 0, 1, 1], [0.1, 0.3, 0.7, 0.9])
    assert m_perfect["image_auroc"] == 1.0
    assert m_perfect["image_f1"] == 1.0
    assert m_perfect["false_negatives"] == 0
    assert m_perfect["false_positives"] == 0

    # 分数恰好等于 0.5 不判缺陷（与 pred_label 一致），但 AUROC 仍按排序计算。
    m_tie = ac.compute_image_metrics([0, 0, 1, 1], [0.2, 0.5, 0.5, 0.8])
    assert math.isclose(m_tie["image_auroc"], 0.875, abs_tol=1e-12)
    assert math.isclose(m_tie["image_f1"], 2 / 3, abs_tol=1e-12)
    assert m_tie["false_negatives"] == 1
    assert m_tie["false_positives"] == 0

    with pytest.raises(ValueError, match="both good"):
        ac.compute_image_metrics([0, 0, 0], [0.1, 0.2, 0.3])


def test_compute_suggested_threshold_and_cache_capacity() -> None:
    # 良品与缺陷原始分可分开：中点 (0.1 + 0.5)/2 = 0.3，
    # 换算为 (0.3 - 0.5)/(0.9 - 0.1) + 0.5 = 0.25。
    thr = ac.compute_suggested_threshold(
        good_raw_scores=[0.1, 0.05],
        defect_raw_scores=[0.5, 0.9],
        image_threshold=0.5,
        image_min=0.1,
        image_max=0.9,
    )
    assert thr is not None and math.isclose(thr, 0.25, abs_tol=1e-12)

    # 归一化中点落到 <= 0 时裁到正下界 (0, 1]；超过 1 时裁到 1.0。
    thr_low = ac.compute_suggested_threshold(
        good_raw_scores=[0.1],
        defect_raw_scores=[0.5],
        image_threshold=0.5,
        image_min=0.1,
        image_max=0.5,
    )
    assert thr_low is not None and 0.0 < thr_low <= 1.0

    thr_high = ac.compute_suggested_threshold(
        good_raw_scores=[0.8],
        defect_raw_scores=[0.9],
        image_threshold=0.2,
        image_min=0.1,
        image_max=0.9,
    )
    assert thr_high == 1.0

    # 重叠、接触、缺少缺陷图或归一化参数无效时返回 None。
    assert (
        ac.compute_suggested_threshold(
            good_raw_scores=[0.5],
            defect_raw_scores=[0.5],
            image_threshold=0.5,
            image_min=0.1,
            image_max=0.9,
        )
        is None
    )
    assert (
        ac.compute_suggested_threshold(
            good_raw_scores=[0.6],
            defect_raw_scores=[0.4],
            image_threshold=0.5,
            image_min=0.1,
            image_max=0.9,
        )
        is None
    )
    assert (
        ac.compute_suggested_threshold(
            good_raw_scores=[0.1],
            defect_raw_scores=[],
            image_threshold=0.5,
            image_min=0.1,
            image_max=0.9,
        )
        is None
    )
    assert (
        ac.compute_suggested_threshold(
            good_raw_scores=[0.1],
            defect_raw_scores=[0.5],
            image_threshold=0.5,
            image_min=0.5,
            image_max=0.5,
        )
        is None
    )

    # 缓存容量按总字节数限制：S=1008 时每张约 12 MB，2 GiB 下总容量严格 <= 2 GiB。
    cap_1008 = td.dataset_cache_capacity(1008)
    assert cap_1008 > 0
    assert cap_1008 * 3 * 1008 * 1008 * 4 <= td.MAX_CACHE_BYTES
    assert (cap_1008 + 1) * 3 * 1008 * 1008 * 4 > td.MAX_CACHE_BYTES
    assert td.dataset_cache_capacity(392, max_cache_bytes=0) == 0


def test_cli_validation_and_no_overwrite(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    good_dir = tmp_path / "good"
    good_dir.mkdir()
    for i in range(10):
        (good_dir / f"img_{i:02d}.png").write_bytes(b"stub")

    # size 不是 14 的倍数。
    rc = td.main(["--good", str(good_dir), "--out", str(tmp_path / "out1"), "--size", "300"])
    assert rc == 1
    assert "multiple of 14" in capsys.readouterr().err

    # 未知 encoder。
    rc = td.main(["--good", str(good_dir), "--out", str(tmp_path / "out2"), "--encoder", "tiny"])
    assert rc == 1
    assert "unsupported encoder" in capsys.readouterr().err

    # 输出目录已有 model.json 时拒绝覆盖。
    existing = tmp_path / "existing"
    existing.mkdir()
    (existing / "model.json").write_text("{}", encoding="utf-8")
    rc = td.main(["--good", str(good_dir), "--out", str(existing)])
    assert rc == 1
    assert "model.json" in capsys.readouterr().err


def test_failed_onnx_validation_leaves_no_output_files(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """导出的 ONNX 结构校验失败时必须报错退出，且 --out 下不留下 model.json / model.onnx。"""
    good_dir = tmp_path / "good"
    good_dir.mkdir()
    for i in range(10):
        (good_dir / f"g_{i:02d}.png").write_bytes(b"stub")
    out_dir = tmp_path / "out_fail"

    class _FakeScalar:
        def __init__(self, value: float) -> None:
            self._v = value

        def detach(self) -> _FakeScalar:
            return self

        def cpu(self) -> _FakeScalar:
            return self

        def item(self) -> float:
            return self._v

    class _FakeTensor:
        def unsqueeze(self, _dim: int) -> _FakeTensor:
            return self

    class _FakeModel:
        def __init__(self, **_kwargs: object) -> None:
            self.pre_processor = lambda x: x
            self.model = lambda _x: types.SimpleNamespace(pred_score=[_FakeScalar(0.35)])

            class _FakePost:
                image_threshold = _FakeScalar(0.5)
                image_min = _FakeScalar(0.1)
                image_max = _FakeScalar(0.9)
                pixel_threshold = _FakeScalar(0.5)
                pixel_min = _FakeScalar(0.1)
                pixel_max = _FakeScalar(0.9)

                def __call__(self, _raw: object) -> object:
                    return types.SimpleNamespace(pred_score=[_FakeScalar(0.2)])

            self.post_processor = _FakePost()

        def eval(self) -> _FakeModel:
            return self

        def cpu(self) -> _FakeModel:
            return self

        def to_onnx(self, export_root: Path, model_file_name: str = "model", **_kw: object) -> Path:
            p = Path(export_root) / f"{model_file_name}.onnx"
            p.write_bytes(b"fake-onnx")
            return p

    class _FakeEngine:
        def __init__(self, **_kwargs: object) -> None:
            pass

        def fit(self, **_kwargs: object) -> None:
            pass

        def validate(self, **_kwargs: object) -> None:
            pass

    class _NoGrad:
        def __enter__(self) -> None:
            return None

        def __exit__(self, *_exc: object) -> None:
            return None

    fake_pl = types.ModuleType("lightning.pytorch")
    fake_pl.seed_everything = lambda *_a, **_kw: None  # type: ignore[attr-defined]
    fake_pl.Callback = object  # type: ignore[attr-defined]
    fake_lightning = types.ModuleType("lightning")
    fake_lightning.pytorch = fake_pl  # type: ignore[attr-defined]

    fake_torch = types.ModuleType("torch")
    fake_torch.no_grad = lambda: _NoGrad()  # type: ignore[attr-defined]
    fake_torch.cuda = types.SimpleNamespace(is_available=lambda: False)  # type: ignore[attr-defined]
    fake_torch.backends = types.SimpleNamespace(  # type: ignore[attr-defined]
        mps=types.SimpleNamespace(is_available=lambda: False)
    )

    fake_v2 = types.ModuleType("torchvision.transforms.v2")
    fake_v2.Compose = lambda xs: xs  # type: ignore[attr-defined]
    fake_v2.Resize = lambda *a, **kw: ("resize", a, kw)  # type: ignore[attr-defined]
    fake_v2.Normalize = lambda *a, **kw: ("norm", a, kw)  # type: ignore[attr-defined]
    fake_tv_transforms = types.ModuleType("torchvision.transforms")
    fake_tv_transforms.v2 = fake_v2  # type: ignore[attr-defined]
    fake_tv = types.ModuleType("torchvision")
    fake_tv.transforms = fake_tv_transforms  # type: ignore[attr-defined]

    fake_anomalib = types.ModuleType("anomalib")
    fake_engine_mod = types.ModuleType("anomalib.engine")
    fake_engine_mod.Engine = _FakeEngine  # type: ignore[attr-defined]
    fake_dinomaly_mod = types.ModuleType("anomalib.models.image.dinomaly")
    fake_dinomaly_mod.Dinomaly = _FakeModel  # type: ignore[attr-defined]
    fake_pre_mod = types.ModuleType("anomalib.pre_processing")
    fake_pre_mod.PreProcessor = lambda transform=None: transform  # type: ignore[attr-defined]

    for mod_name, mod_obj in {
        "lightning": fake_lightning,
        "lightning.pytorch": fake_pl,
        "torch": fake_torch,
        "torchvision": fake_tv,
        "torchvision.transforms": fake_tv_transforms,
        "torchvision.transforms.v2": fake_v2,
        "anomalib": fake_anomalib,
        "anomalib.engine": fake_engine_mod,
        "anomalib.models": types.ModuleType("anomalib.models"),
        "anomalib.models.image": types.ModuleType("anomalib.models.image"),
        "anomalib.models.image.dinomaly": fake_dinomaly_mod,
        "anomalib.pre_processing": fake_pre_mod,
    }.items():
        monkeypatch.setitem(sys.modules, mod_name, mod_obj)

    monkeypatch.setattr(
        td,
        "_build_datamodule",
        lambda **kw: (
            object(),
            [(p, 0) for p in kw["val_good_paths"]] + [(p, 1) for p in kw["val_defect_paths"]],
        ),
    )
    monkeypatch.setattr(td, "load_and_preprocess_image", lambda _p, _s: _FakeTensor())
    # 模拟导出的 ONNX 缺少 anomaly_map 输出，触发校验失败。
    monkeypatch.setattr(
        td,
        "_inspect_exported_onnx",
        lambda _p: (
            [TensorSpec("input", "float32", (1, 3, 112, 112))],
            [TensorSpec("pred_score", "float32", (1,))],
            17,
        ),
    )

    with pytest.raises(ValueError, match="anomaly_map"):
        td.train_and_export_dinomaly(
            good_dir=good_dir,
            out_dir=out_dir,
            size=112,
            max_steps=1,
            batch_size=2,
            device="cpu",
        )
    assert not out_dir.exists()
    assert not (out_dir / "model.json").exists()
    assert not (out_dir / "model.onnx").exists()


def test_preprocess_image_tensor_matches_pure_python() -> None:
    """确认训练实际走的向量化预处理与纯 Python 参考实现逐像素一致（最大差 <= 1e-6）。"""
    np = pytest.importorskip("numpy")
    torch = pytest.importorskip("torch")

    rng = np.random.default_rng(20261210)
    # 覆盖：放大（9x13->28）、缩小（41x29->14）、非正方形（23x37->28）、同尺寸（14x14->14）。
    size_cases = [
        (9, 13, 28),
        (41, 29, 14),
        (23, 37, 28),
        (14, 14, 14),
    ]
    channel_specs = [None, 1, 3, 4]  # None 表示 2D 单通道数组 (H, W)
    depth_specs = [
        ("u8", np.uint8),
        ("u16", np.uint16),
        ("f32", np.float32),
    ]

    for h, w, target_s in size_cases:
        for ch in channel_specs:
            shape = (h, w) if ch is None else (h, w, ch)
            for depth_name, np_dtype in depth_specs:
                if depth_name == "u8":
                    arr = rng.integers(0, 256, size=shape, dtype=np_dtype)
                elif depth_name == "u16":
                    arr = rng.integers(0, 65536, size=shape, dtype=np_dtype)
                else:
                    arr = rng.random(size=shape, dtype=np_dtype)

                for color_order in ("bgr", "rgb"):
                    got_t = ac.preprocess_image_tensor(arr, target_s, color_order=color_order)
                    assert got_t.dtype == torch.float32
                    assert tuple(got_t.shape) == (3, target_s, target_s)
                    want_list = ac.preprocess_pixels(
                        arr.tolist(), target_s, depth=depth_name, color_order=color_order
                    )
                    want_arr = np.asarray(want_list, dtype=np.float32)
                    max_diff = float(np.max(np.abs(got_t.numpy() - want_arr)))
                    assert max_diff <= 1e-6, (
                        f"mismatch for shape={shape}, target={target_s}, depth={depth_name}, "
                        f"color={color_order}: max_diff={max_diff}"
                    )


def test_load_and_preprocess_image_matches_pure_python_with_chinese_paths(
    tmp_path: Path,
) -> None:
    """确认中文路径下的 8/16 位 PNG 及带 EXIF 方向的 JPEG 读图与预处理和纯函数/oi_cli 一致。"""
    np = pytest.importorskip("numpy")
    pytest.importorskip("torch")
    cv2 = pytest.importorskip("cv2")

    rng = np.random.default_rng(13579)
    cn_dir = tmp_path / "中文测试目录_预处理"
    cn_dir.mkdir()

    # 覆盖：8 位单通道/BGR/BGRA，16 位单通道/BGR，以及非正方形缩放和同尺寸。
    cases = [
        ("灰度_8位.png", rng.integers(0, 256, size=(23, 37), dtype=np.uint8), "u8", 28),
        ("彩色_8位.png", rng.integers(0, 256, size=(23, 37, 3), dtype=np.uint8), "u8", 28),
        ("透明_8位.png", rng.integers(0, 256, size=(23, 37, 4), dtype=np.uint8), "u8", 28),
        ("灰度_16位.png", rng.integers(0, 65536, size=(23, 37), dtype=np.uint16), "u16", 28),
        ("彩色_16位.png", rng.integers(0, 65536, size=(28, 28, 3), dtype=np.uint16), "u16", 28),
    ]

    for filename, arr, depth_name, target_s in cases:
        file_path = cn_dir / filename
        ok, encoded = cv2.imencode(".png", arr)
        assert ok
        file_path.write_bytes(encoded.tobytes())

        got = ac.load_and_preprocess_image(file_path, target_s).numpy()
        want = np.asarray(
            ac.preprocess_pixels(arr.tolist(), target_s, depth=depth_name, color_order="bgr"),
            dtype=np.float32,
        )
        max_diff = float(np.max(np.abs(got - want)))
        assert max_diff <= 1e-6, f"mismatch for {filename}: max_diff={max_diff}"


def test_load_and_preprocess_image_applies_exif_orientation(tmp_path: Path) -> None:
    """确认带 EXIF Orientation 的 JPEG 按方向旋转，与 oi_cli（IMREAD_ANYDEPTH|ANYCOLOR）一致。"""
    np = pytest.importorskip("numpy")
    pytest.importorskip("torch")
    cv2 = pytest.importorskip("cv2")
    pil_image = pytest.importorskip("PIL.Image")

    cn_dir = tmp_path / "中文目录_exif"
    cn_dir.mkdir()
    # 构造宽 32、高 16 的不对称横图（左亮右暗），加 Orientation=6 后旋转成宽 16、高 32（上亮下暗）。
    raw_rgb = np.zeros((16, 32, 3), dtype=np.uint8)
    raw_rgb[:, :16, :] = 220
    raw_rgb[:, 16:, :] = 30
    exif = pil_image.Exif()
    exif[274] = 6  # Orientation = Rotate 90 CW
    jpg_path = cn_dir / "方向测试_exif.jpg"
    pil_image.fromarray(raw_rgb, mode="RGB").save(jpg_path, format="JPEG", quality=98, exif=exif)

    got_jpg = ac.load_and_preprocess_image(jpg_path, 14).numpy()
    # 旋转后应为上亮（y=0..6）下暗（y=7..13），而非左亮右暗。
    assert float(got_jpg[:, :6, :].mean()) > 0.7
    assert float(got_jpg[:, 8:, :].mean()) < 0.25

    # 同时确认和 oi_cli 相同的 IMREAD_ANYDEPTH | IMREAD_ANYCOLOR 解码结果逐像素一致。
    decoded = cv2.imdecode(
        np.frombuffer(jpg_path.read_bytes(), dtype=np.uint8),
        cv2.IMREAD_ANYDEPTH | cv2.IMREAD_ANYCOLOR,
    )
    assert decoded is not None and decoded.shape[:2] == (32, 16)
    want_jpg = np.asarray(
        ac.preprocess_pixels(decoded.tolist(), 14, depth="u8", color_order="bgr"),
        dtype=np.float32,
    )
    assert float(np.max(np.abs(got_jpg - want_jpg))) <= 1e-6
