# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""oi_tools.train_patchcore 的纯函数、留一法、采样上限与端到端随机编码器测试。"""
from __future__ import annotations

import json
import math
import subprocess
import sys
from pathlib import Path

import pytest

from oi_tools import train_patchcore as tp
from oi_tools.anomaly_common import StepHooks
from oi_tools.model_meta import SCHEMA_VERSION, ModelMeta


def test_import_without_optional_dependencies() -> None:
    """不装 torch / timm / anomalib / onnx / onnxruntime / numpy / cv2 也能导入并跑纯函数。"""
    code = "\n".join(
        [
            "import sys",
            "for mod in ('torch', 'timm', 'anomalib', 'onnx', 'onnxruntime', "
            "'onnxscript', 'numpy', 'cv2', 'safetensors'):",
            "    sys.modules[mod] = None",
            "import oi_tools.train_patchcore as m",
            "m.validate_patchcore_params(size=392, batch_size=8, seed=0, device='auto')",
            "assert m.normalize_score(0.3, 0.3) == 0.5",
            "m.build_arg_parser().format_help()",
        ]
    )
    proc = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, check=False)
    assert proc.returncode == 0, proc.stderr


def test_validate_params_and_feature_memory_limit() -> None:
    tp.validate_patchcore_params(size=112, batch_size=4, seed=7, device="cpu", bank_limit=100)
    with pytest.raises(ValueError, match="multiple of 14"):
        tp.validate_patchcore_params(size=300, batch_size=8, seed=0, device="auto")
    with pytest.raises(ValueError, match="batch_size"):
        tp.validate_patchcore_params(size=392, batch_size=0, seed=0, device="auto")
    with pytest.raises(ValueError, match="seed"):
        tp.validate_patchcore_params(size=392, batch_size=8, seed=True, device="auto")  # type: ignore[arg-type]
    with pytest.raises(ValueError, match="unsupported device"):
        tp.validate_patchcore_params(size=392, batch_size=8, seed=0, device="tpu")
    with pytest.raises(ValueError, match="bank_limit"):
        tp.validate_patchcore_params(size=392, batch_size=8, seed=0, device="auto", bank_limit=1)

    # 1000 张 392x392 约 1.12 GiB，允许；超过 2 GiB 时明确提示减少张数或改小边长。
    bytes_1000 = tp.check_feature_memory(1000, 392)
    assert 1_100_000_000 < bytes_1000 < tp.MAX_FEATURE_BYTES
    with pytest.raises(ValueError, match="fewer good images or a smaller --size"):
        tp.check_feature_memory(2000, 392)


def test_normalize_score_and_forbidden_onnx_ops() -> None:
    with pytest.raises(ValueError, match="almost identical"):
        tp.compute_thresholds([0.0, 1e-7], 1e-6)
    img_thr, pix_thr = tp.compute_thresholds([0.1, 0.25], 0.5)
    assert math.isclose(img_thr, 0.3, abs_tol=1e-12)
    assert math.isclose(pix_thr, 0.6, abs_tol=1e-12)

    assert math.isclose(tp.normalize_score(0.0, 0.4), 0.0, abs_tol=1e-12)
    assert math.isclose(tp.normalize_score(0.4, 0.4), 0.5, abs_tol=1e-12)
    assert math.isclose(tp.normalize_score(0.8, 0.4), 1.0, abs_tol=1e-12)
    assert tp.normalize_score(2.0, 0.4) == 1.0

    tp.validate_onnx_no_dynamic_ops(["MatMul", "ReduceMax", "TopK", "Resize", "Clip"])
    for bad in ("NonZero", "Loop", "If"):
        with pytest.raises(ValueError, match=bad):
            tp.validate_onnx_no_dynamic_ops(["MatMul", bad, "Clip"])


def test_build_model_meta_and_train_report_fields(tmp_path: Path) -> None:
    meta = tp.build_model_meta(size=392, onnx_opset=17, data_label="part_a")
    assert meta.name == "patchcore-small-part_a"
    assert meta.task == "anomaly"
    assert meta.architecture == "patchcore-small"
    assert meta.mean == [0.0, 0.0, 0.0] and meta.std == [1.0, 1.0, 1.0]
    assert meta.classes == [] and meta.max_detections == 0
    assert meta.schema_version == SCHEMA_VERSION
    meta_path = tmp_path / "model.json"
    meta.save(meta_path)
    assert ModelMeta.load(meta_path) == meta

    # 报告字段与界面 anomalyResult 兼容，且不含 Dinomaly 专有字段。
    theta = 0.24
    samples = [
        {"filename": "g1.png", "label": "good", "raw_score": 0.10, "score": 0.10 / (2 * theta)},
        {"filename": "g2.png", "label": "good", "raw_score": 0.20, "score": 0.20 / (2 * theta)},
        {"filename": "d1.png", "label": "defect", "raw_score": 0.40, "score": 0.40 / (2 * theta)},
    ]
    report = tp.build_train_report(
        anomalib_version="2.9.0",
        torch_version="2.15.0",
        size=392,
        batch_size=8,
        seed=0,
        device="cpu",
        onnx_opset=18,
        good_count=12,
        bank_size=9408,
        val_defect_count=1,
        train_time_sec=3.21,
        image_threshold=theta,
        pixel_threshold=0.30,
        validation_records=samples,
    )
    assert report["good_count"] == 12
    assert report["bank_size"] == 9408
    assert report["val_defect_count"] == 1
    assert report["validation_samples"] == samples
    assert report["val_good_score_range"]["max"] == pytest.approx(0.20 / (2 * theta))
    assert report["post_processor"]["image_min"] == 0.0
    assert report["post_processor"]["image_max"] == pytest.approx(2 * theta)
    # 建议阈值 = ((0.20 + 0.40) / 2) / (2 * 0.24) = 0.30 / 0.48 = 0.625。
    assert report["suggested_threshold"] == pytest.approx(0.625)
    assert report["metrics"]["image_auroc"] == 1.0
    assert report["metrics"]["false_negatives"] == 0
    assert report["metrics"]["false_positives"] == 0
    for forbidden_key in ("max_steps", "val_ratio", "val_good_count"):
        assert forbidden_key not in report


def test_suggested_threshold_catches_obvious_defects() -> None:
    """缺陷的原始分远高于 2θ（归一化后都是 1）时，建议阈值要小于 1，不然一张都查不出来。"""
    theta = 0.066
    raw = [("good", 0.03), ("good", 0.055), ("defect", 0.35), ("defect", 0.59)]
    records = [
        {
            "filename": f"{i}.png",
            "label": label,
            "raw_score": score,
            "score": tp.normalize_score(score, theta),
        }
        for i, (label, score) in enumerate(raw)
    ]
    report = tp.build_train_report(
        anomalib_version="2.9.0",
        torch_version="2.15.0",
        size=392,
        batch_size=8,
        seed=0,
        device="cpu",
        onnx_opset=18,
        good_count=10,
        bank_size=7840,
        val_defect_count=2,
        train_time_sec=1.0,
        image_threshold=theta,
        pixel_threshold=0.1,
        validation_records=records,
    )
    suggested = report["suggested_threshold"]
    assert suggested == pytest.approx((0.055 / (2 * theta) + 1.0) / 2)
    for record in records:
        assert (record["score"] > suggested) == (record["label"] == "defect")


def test_cli_validation_and_few_good_images(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    good_dir = tmp_path / "good"
    good_dir.mkdir()
    for i in range(9):
        (good_dir / f"g_{i:02d}.png").write_bytes(b"stub")
    rc = tp.main(["--good", str(good_dir), "--out", str(tmp_path / "out")])
    assert rc == 1
    assert "at least 10" in capsys.readouterr().err

    (good_dir / "g_09.png").write_bytes(b"stub")
    rc = tp.main(
        [
            "--good",
            str(good_dir),
            "--out",
            str(tmp_path / "out2"),
            "--encoder-weights",
            str(tmp_path / "missing.safetensors"),
        ]
    )
    assert rc == 1
    assert "encoder weights file not found" in capsys.readouterr().err


def test_leave_one_out_two_identical_and_one_different() -> None:
    """两张完全一样的图去掉自己后互为最近邻得 0 分，另一张不一样的图得分最高。"""
    torch = pytest.importorskip("torch")
    import torch.nn.functional as F

    g = torch.Generator().manual_seed(123)
    same = F.normalize(torch.randn(16, 32, generator=g), dim=-1)
    diff = F.normalize(-same + 0.3 * torch.randn(16, 32, generator=g), dim=-1)
    good_features = torch.stack([same, same.clone(), diff], dim=0)  # [3, 16, 32]
    bank = good_features.reshape(-1, 32)
    bank_image_ids = torch.arange(3, dtype=torch.int64).repeat_interleave(16)

    scores, max_patch = tp.score_good_leave_one_out(good_features, bank, bank_image_ids)
    assert scores[0] == pytest.approx(0.0, abs=1e-6)
    assert scores[1] == pytest.approx(0.0, abs=1e-6)
    assert scores[2] > 0.5
    assert max_patch >= scores[2]


def test_select_memory_bank_caps_at_limit_and_is_reproducible() -> None:
    """特征超过上限时 KCenterGreedy 选出恰好等于上限个特征，同一种子两次一致。"""
    torch = pytest.importorskip("torch")
    pytest.importorskip("anomalib")
    import torch.nn.functional as F

    g = torch.Generator().manual_seed(42)
    feats = F.normalize(torch.randn(10, 64, 32, generator=g), dim=-1)  # 共 640 个特征
    picked: list[tuple[int, int]] = []
    bank1, ids1 = tp.select_memory_bank(
        feats, bank_limit=120, seed=7, device="cpu", on_picked=lambda *p: picked.append(p)
    )
    assert picked == [(100, 120), (120, 120)]
    bank2, ids2 = tp.select_memory_bank(feats, bank_limit=120, seed=7, device="cpu")
    assert tuple(bank1.shape) == (120, 32)
    assert tuple(ids1.shape) == (120,)
    assert torch.equal(bank1, bank2)
    assert torch.equal(ids1, ids2)

    # 未超过上限时全部保留。
    bank_all, ids_all = tp.select_memory_bank(feats, bank_limit=1000, seed=7, device="cpu")
    assert int(bank_all.shape[0]) == 640
    assert int(ids_all.shape[0]) == 640


def test_end_to_end_random_encoder_export_and_reproducibility(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """用随机参数小编码器（不下载权重）走通完整建库、留一法、导出、ONNX Runtime 校验与复现。"""
    np = pytest.importorskip("numpy")
    torch = pytest.importorskip("torch")
    timm = pytest.importorskip("timm")
    pytest.importorskip("anomalib")
    pytest.importorskip("onnx")
    ort = pytest.importorskip("onnxruntime")
    cv2 = pytest.importorskip("cv2")
    safetensors_torch = pytest.importorskip("safetensors.torch")

    size = 112
    # 生成随机参数的 DINOv2-small 权重写到临时文件，不联网下载任何权重。
    torch.manual_seed(0)
    enc = timm.create_model(
        "vit_small_patch14_reg4_dinov2", pretrained=False, img_size=size, num_classes=0
    )
    weights_path = tmp_path / "random_dinov2_small.safetensors"
    safetensors_torch.save_file(enc.state_dict(), str(weights_path))

    # 10 张相近纹理的合成良品图 + 2 张带明显色块的缺陷图。
    rng = np.random.default_rng(2026)
    base = rng.integers(90, 140, size=(size, size, 3), dtype=np.uint8)
    good_dir = tmp_path / "良品"
    defect_dir = tmp_path / "缺陷"
    good_dir.mkdir()
    defect_dir.mkdir()
    good_paths: list[Path] = []
    defect_paths: list[Path] = []
    for i in range(10):
        noise = rng.integers(-6, 7, size=(size, size, 3), dtype=np.int16)
        img = np.clip(base.astype(np.int16) + noise, 0, 255).astype(np.uint8)
        p = good_dir / f"good_{i:02d}.png"
        ok, buf = cv2.imencode(".png", img)
        assert ok
        p.write_bytes(buf.tobytes())
        good_paths.append(p)
    for i in range(2):
        img = base.copy()
        img[24 + i * 20 : 64 + i * 20, 30:70] = (10, 240, 240)
        p = defect_dir / f"defect_{i:02d}.png"
        ok, buf = cv2.imencode(".png", img)
        assert ok
        p.write_bytes(buf.tobytes())
        defect_paths.append(p)

    class _Recorder(StepHooks):
        def __init__(self) -> None:
            self.stages: list[str] = []
            self.steps: list[tuple[int, int]] = []
            self.losses: list[tuple[int, float]] = []

        def stage(self, name: str) -> None:
            self.stages.append(name)

        def step_finished(self, step: int, max_steps: int) -> None:
            self.steps.append((step, max_steps))

        def loss(self, step: int, value: float) -> None:
            self.losses.append((step, value))

    out1 = tmp_path / "out_run1"
    hooks1 = _Recorder()
    meta1, report1 = tp.train_on_images(
        good_paths,
        defect_paths,
        out1,
        data_label="synth",
        size=size,
        batch_size=4,
        seed=5,
        device="cpu",
        encoder_weights=weights_path,
        hooks=hooks1,
        bank_limit=200,  # 10 * 64 = 640 > 200，覆盖 KCenterGreedy 采样分支
    )

    assert hooks1.stages == ["train", "evaluate", "export"]
    # 提特征每批报一次；挑特征折成 40 步，挑到 100 个和挑完时各报一次。
    assert hooks1.steps == [(4, 50), (8, 50), (10, 50), (30, 50), (50, 50)]
    assert hooks1.losses == []

    for fname in ("model.onnx", "model.json", "train_report.json"):
        assert (out1 / fname).is_file()
    reloaded = ModelMeta.load(out1 / "model.json")
    assert reloaded == meta1
    assert reloaded.task == "anomaly" and reloaded.architecture == "patchcore-small"
    assert report1["bank_size"] == 200 and report1["good_count"] == 10
    saved_report = json.loads((out1 / "train_report.json").read_text(encoding="utf-8"))
    assert saved_report == report1
    for forbidden_key in ("max_steps", "val_ratio", "val_good_count"):
        assert forbidden_key not in saved_report

    # 导出的 ONNX 用 ONNX Runtime 跑缺陷图，分数与训练报告一致。
    from oi_tools.anomaly_common import load_and_preprocess_image

    sess = ort.InferenceSession(str(out1 / "model.onnx"), providers=["CPUExecutionProvider"])
    defect_tensor = load_and_preprocess_image(defect_paths[0], size).unsqueeze(0).numpy()
    ort_score, ort_map = sess.run(["pred_score", "anomaly_map"], {"input": defect_tensor})
    defect_rec = next(r for r in report1["validation_samples"] if r["filename"] == "defect_00.png")
    assert float(ort_score[0]) == pytest.approx(defect_rec["score"], abs=1e-3)
    assert ort_map.shape == (1, 1, size, size)

    # 同一种子再跑一次，分数完全一致。
    out2 = tmp_path / "out_run2"
    _, report2 = tp.train_on_images(
        good_paths,
        defect_paths,
        out2,
        data_label="synth",
        size=size,
        batch_size=4,
        seed=5,
        device="cpu",
        encoder_weights=weights_path,
        bank_limit=200,
    )
    assert [s["score"] for s in report1["validation_samples"]] == pytest.approx(
        [s["score"] for s in report2["validation_samples"]], abs=1e-6
    )

    # 良品全是同一张图：说清楚原因，不写出文件。
    with pytest.raises(ValueError, match="almost identical"):
        tp.train_on_images(
            [good_paths[0]] * 10,
            [],
            tmp_path / "out_same",
            data_label="synth",
            size=size,
            device="cpu",
            encoder_weights=weights_path,
        )
    assert not (tmp_path / "out_same").exists()

    # ONNX Runtime 校验超差时不向输出目录写入任何文件。
    out_fail = tmp_path / "out_parity_fail"
    monkeypatch.setattr(
        tp,
        "_verify_onnx_parity",
        lambda *_a, **_kw: (_ for _ in ()).throw(
            RuntimeError("ONNX Runtime output diverges from PyTorch")
        ),
    )
    with pytest.raises(RuntimeError, match="diverges"):
        tp.train_on_images(
            good_paths,
            defect_paths,
            out_fail,
            data_label="synth",
            size=size,
            batch_size=4,
            seed=5,
            device="cpu",
            encoder_weights=weights_path,
            bank_limit=200,
        )
    assert not out_fail.exists()
