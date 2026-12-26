# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""oi_tools.train_dfine 的测试：参数、SHA256、训练一轮、导出、接着训练、提前结束与 ONNX 一致性。

不下载任何权重；含训练与导出的用例需要装 torch、transformers、albumentations、onnx、onnxruntime。
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path
from typing import Any

import pytest

from oi_tools import train_dfine as td
from oi_tools.detection_training import OUTPUT_FILES, WORK_DIR_NAME, TrainingHooks
from oi_tools.export_rfdetr import WrongVariantError
from oi_tools.model_meta import ModelMeta


def parse(tmp_path: Path, *extra: str) -> argparse.Namespace:
    required = [
        "--data",
        str(tmp_path / "data"),
        "--variant",
        "d-fine-nano",
        "--out",
        str(tmp_path / "out"),
    ]
    return td.build_arg_parser().parse_args([*required, *extra])


def test_import_without_optional_dependencies() -> None:
    code = (
        "import sys\n"
        "for mod in ('transformers', 'torch', 'numpy', 'cv2', 'PIL', 'onnx', 'onnxruntime',"
        " 'safetensors', 'huggingface_hub', 'albumentations'):\n"
        "    sys.modules[mod] = None\n"
        "import oi_tools.train_dfine as m\n"
        "m.build_arg_parser().format_help()\n"
    )
    subprocess.run([sys.executable, "-c", code], check=True)


def test_validate_args_and_coco_sha256(tmp_path: Path) -> None:
    weights = tmp_path / "model.safetensors"
    weights.write_bytes(b"not-real-coco-weights")

    args = parse(tmp_path, "--coco-weights", str(weights))
    td.validate_args(args)
    assert args.init == "coco" and args.license_expr == "Apache-2.0"

    with pytest.raises(ValueError, match="expected SHA256"):
        td.verify_coco_weights(weights, "d-fine-nano")

    with pytest.raises(ValueError, match="--coco-weights is required"):
        td.validate_args(parse(tmp_path))
    with pytest.raises(FileNotFoundError, match="--coco-weights file not found"):
        td.validate_args(parse(tmp_path, "--coco-weights", str(tmp_path / "missing.safetensors")))
    with pytest.raises(ValueError, match="--coco-weights is only for --init coco"):
        td.validate_args(parse(tmp_path, "--init", "random", "--coco-weights", str(weights)))
    with pytest.raises(ValueError, match="unsupported variant"):
        td.validate_args(parse(tmp_path, "--variant", "d-fine-large", "--init", "random"))
    with pytest.raises(ValueError, match="--epochs must be at least 1"):
        td.validate_args(parse(tmp_path, "--init", "random", "--epochs", "0"))
    with pytest.raises(ValueError, match="--lr must be a positive number"):
        td.validate_args(parse(tmp_path, "--init", "random", "--lr", "0"))


def test_checkpoint_requires_license_and_build_meta(tmp_path: Path) -> None:
    ckpt = tmp_path / "上次.pth"
    with pytest.raises(FileNotFoundError, match="--init checkpoint not found"):
        td.validate_args(parse(tmp_path, "--init", str(ckpt)))
    ckpt.touch()
    with pytest.raises(ValueError, match="--license is required"):
        td.validate_args(parse(tmp_path, "--init", str(ckpt)))
    args = parse(tmp_path, "--init", str(ckpt), "--license", "Apache-2.0")
    td.validate_args(args)

    meta = td.build_model_meta(
        variant="d-fine-nano",
        classes=["孔", "划痕"],
        name="零件-dfine",
        license_expr="Apache-2.0",
        source="ustc-community/dfine-nano-coco (Apache-2.0, pre-trained on COCO)",
    )
    assert meta.task == "detect" and meta.architecture == "d-fine-nano"
    assert (meta.input_width, meta.input_height) == (640, 640)
    assert meta.mean == [0.0, 0.0, 0.0] and meta.std == [1.0, 1.0, 1.0]
    assert meta.classes == ["孔", "划痕"] and meta.max_detections == 300


def _require_dfine_deps() -> tuple[Any, Any, Any, Any]:
    np = pytest.importorskip("numpy")
    cv2 = pytest.importorskip("cv2")
    torch = pytest.importorskip("torch")
    pytest.importorskip("transformers")
    pytest.importorskip("albumentations")
    pytest.importorskip("onnx")
    ort = pytest.importorskip("onnxruntime")
    return np, cv2, torch, ort


def _make_tiny_dataset(root: Path, classes: list[str], *, include_empty: bool = True) -> Path:
    import cv2
    import numpy as np

    root.mkdir(parents=True)
    (root / "classes.txt").write_text("\n".join(classes) + "\n", encoding="utf-8")
    rng = np.random.default_rng(0)
    # 每个类别 2 张图（保证训练和验证集各至少 1 张），另加 2 张无目标良品图覆盖空标签张量。
    specs: list[tuple[str, str]] = []
    for cls_idx in range(len(classes)):
        specs.append((f"cls{cls_idx}_a", f"{cls_idx} 0.35 0.40 0.25 0.25\n"))
        specs.append((f"cls{cls_idx}_b", f"{cls_idx} 0.65 0.60 0.20 0.20\n"))
    if include_empty:
        specs.extend([("good_0", ""), ("good_1", "")])
    for stem, label_text in specs:
        img = rng.integers(30, 220, size=(64, 64, 3), dtype=np.uint8)
        ok, buf = cv2.imencode(".png", img)
        assert ok
        (root / f"{stem}.png").write_bytes(buf.tobytes())
        (root / f"{stem}.txt").write_text(label_text, encoding="utf-8")
    return root


def _make_args(data: Path, out: Path, **overrides: Any) -> argparse.Namespace:
    base = {
        "data": data,
        "variant": "d-fine-nano",
        "out": out,
        "val_data": None,
        "val_ratio": 0.4,
        "init": "random",
        "coco_weights": None,
        "epochs": 1,
        "batch_size": 2,
        "lr": 1e-4,
        "no_flip": False,
        "seed": 0,
        "device": "cpu",
        "name": None,
        "license_expr": "Apache-2.0",
        "source": "",
    }
    return argparse.Namespace(**{**base, **overrides})


def test_augmentation_follows_seed() -> None:
    np = pytest.importorskip("numpy")
    pytest.importorskip("albumentations")

    img = np.random.default_rng(1).integers(40, 210, size=(64, 64, 3), dtype=np.uint8)
    pipe_a = td._build_augmentation(seed=42)
    pipe_b = td._build_augmentation(seed=42)
    pipe_c = td._build_augmentation(seed=99)
    out_a = [pipe_a(image=img)["image"] for _ in range(10)]
    out_b = [pipe_b(image=img)["image"] for _ in range(10)]
    out_c = [pipe_c(image=img)["image"] for _ in range(10)]
    assert all(np.array_equal(a, b) for a, b in zip(out_a, out_b, strict=True))
    assert any(not np.array_equal(a, c) for a, c in zip(out_a, out_c, strict=True))


def test_train_export_resume_and_early_stop(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    np, _, torch, ort = _require_dfine_deps()

    data_2cls = _make_tiny_dataset(tmp_path / "数据_二类", ["孔", "划痕"], include_empty=True)
    out1 = tmp_path / "模型_初训"

    class RecordingHooks(TrainingHooks):
        def __init__(self, stop_after_batch: int | None = None) -> None:
            self.stages: list[str] = []
            self.batches: list[tuple[int, int, float]] = []
            self.epochs: list[tuple[int, float | None, float | None]] = []
            self._stop_after = stop_after_batch

        def stage(self, name: str) -> None:
            self.stages.append(name)

        def training(self, epoch: int, epochs: int, fraction: float) -> None:
            self.batches.append((epoch, epochs, fraction))

        def epoch_finished(self, epoch: int, loss: float | None, val_ap50: float | None) -> None:
            self.epochs.append((epoch, loss, val_ap50))

        def should_stop(self) -> bool:
            return self._stop_after is not None and len(self.batches) >= self._stop_after

    # 1. 随机参数练一轮并导出（含无目标图）；自定义 hooks 时 train_on 自己不打印每轮摘要。
    hooks = RecordingHooks()
    args1 = _make_args(data_2cls, out1)
    td.validate_args(args1)
    split1 = td.prepare_split(data_2cls, None, args1.val_ratio, args1.seed, need_polygons=False)
    capsys.readouterr()
    report1 = td.train_on(split1, args1, hooks)
    assert "epoch 1" not in capsys.readouterr().out

    assert hooks.stages == ["prepare", "train", "export", "evaluate"]
    assert len(hooks.batches) >= 1 and len(hooks.epochs) == 1
    assert hooks.epochs[0][1] is not None and hooks.epochs[0][1] > 0
    for name in OUTPUT_FILES:
        assert (out1 / name).is_file()
    assert not (out1 / WORK_DIR_NAME).exists()

    meta1 = ModelMeta.load(out1 / "model.json")
    assert meta1.architecture == "d-fine-nano" and meta1.classes == ["孔", "划痕"]
    assert meta1.mean == [0.0, 0.0, 0.0] and meta1.std == [1.0, 1.0, 1.0]
    assert report1["finished_epochs"] == 1 and "transformers" in report1["versions"]
    assert json.loads((out1 / "train_report.json").read_text(encoding="utf-8"))["variant"] == (
        "d-fine-nano"
    )

    ckpt1 = out1 / "checkpoint.pth"
    loaded_ckpt = td.load_checkpoint(ckpt1, "d-fine-nano")
    assert not any(k.startswith(("class_embed.", "bbox_embed.")) for k in loaded_ckpt["model"])

    # 2. 尺寸不对与非 D-FINE（如 RF-DETR）检查点均给出明确错误，不抛 KeyError。
    with pytest.raises(WrongVariantError):
        td.load_checkpoint(ckpt1, "d-fine-small")
    rfdetr_like = tmp_path / "rfdetr.pth"
    torch.save({"model": {"a": torch.zeros(1)}, "args": {"num_queries": 300}}, rfdetr_like)
    with pytest.raises(ValueError, match="not a D-FINE checkpoint"):
        td.load_checkpoint(rfdetr_like, "d-fine-nano")

    # 3. 接着训练（类别数相同）+ 提前结束（第 1 批后即停，跳过剩余轮）。
    out_same = tmp_path / "模型_同类别提前停"
    stop_hooks = RecordingHooks(stop_after_batch=1)
    args_same = _make_args(data_2cls, out_same, init=str(ckpt1), epochs=5, batch_size=1)
    td.validate_args(args_same)
    report_same = td.train_on(split1, args_same, stop_hooks)
    assert len(stop_hooks.batches) == 1 and len(stop_hooks.epochs) == 1
    assert report_same["finished_epochs"] == 1
    assert (out_same / "model.onnx").is_file()

    # 4. 接着训练（类别数不同：3 类）；命令行入口 train() 每轮打印一次轮数、损失、AP50。
    data_3cls = _make_tiny_dataset(
        tmp_path / "数据_三类", ["孔", "划痕", "压伤"], include_empty=False
    )
    out_diff = tmp_path / "模型_不同类别"
    args_diff = _make_args(data_3cls, out_diff, init=str(ckpt1), epochs=1)
    capsys.readouterr()
    report_diff = td.train(args_diff)
    cli_lines = [line for line in capsys.readouterr().out.splitlines() if line.startswith("epoch ")]
    assert len(cli_lines) == 1
    assert "epoch 1/1: loss " in cli_lines[0] and "val AP50 " in cli_lines[0]
    assert ModelMeta.load(out_diff / "model.json").classes == ["孔", "划痕", "压伤"]
    assert report_diff["finished_epochs"] == 1

    # 5. 练到一半出错：保留前面最好一轮的 checkpoint.pth，两个 .bin 缓存已关闭并删掉。
    out_fail = tmp_path / "模型_中途失败"
    args_fail = _make_args(data_2cls, out_fail, epochs=2, batch_size=2)

    class FailOnEpoch2Hooks(TrainingHooks):
        def training(self, epoch: int, epochs: int, fraction: float) -> None:
            if epoch == 2:
                raise RuntimeError("simulated crash on epoch 2")

    with pytest.raises(RuntimeError, match="simulated crash on epoch 2"):
        td.train_on(split1, args_fail, FailOnEpoch2Hooks())
    work_fail = out_fail / WORK_DIR_NAME
    assert (work_fail / "checkpoint.pth").is_file()
    assert not (work_fail / "checkpoint.pth.tmp").exists()
    assert not (work_fail / "train_images.bin").exists()
    assert not (work_fail / "val_images.bin").exists()
    assert td.load_checkpoint(work_fail / "checkpoint.pth", "d-fine-nano")["variant"] == (
        "d-fine-nano"
    )

    # 6. 导出后 ONNX Runtime 与 PyTorch 逐个对比（构造非退化随机权重，避免 topk 浮点并列）。
    torch.manual_seed(7)
    parity_model = td.create_model("d-fine-nano", 2, "random").eval()
    with torch.no_grad():
        for param in parity_model.parameters():
            if param.ndim >= 2:
                param.normal_(0.0, 0.05)
        parity_model.model.enc_score_head.weight.normal_(0.0, 1.0)
    parity_onnx = tmp_path / "parity.onnx"
    td.export_onnx(parity_model, parity_onnx, num_classes=2)
    # 确认 export_onnx 没有把模型切回训练模式。
    assert not parity_model.training

    x = torch.rand(1, 3, td.INPUT_SIZE, td.INPUT_SIZE, dtype=torch.float32)
    with torch.no_grad():
        pt_out = parity_model(pixel_values=x)
        pt_dets = pt_out.pred_boxes.numpy()
        pt_labels = pt_out.logits.numpy()
    sess = ort.InferenceSession(parity_onnx.read_bytes(), providers=["CPUExecutionProvider"])
    ort_dets, ort_labels = sess.run(["dets", "labels"], {"input": x.numpy()})
    assert float(np.max(np.abs(pt_dets - ort_dets))) < 1e-3
    assert float(np.max(np.abs(pt_labels - ort_labels))) < 1e-3
