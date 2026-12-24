#!/usr/bin/env python3
# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""由 PP-OCRv6 官方的 inference.yml 生成 third_party/pp-ocrv6/<模型>/model.json。

官方的模型旁边只有 inference.yml（预处理参数和字表），我们的算子读 model.json。换模型版本时，先从
Hugging Face 下载新版本的 inference.yml，再运行一次：

    python3 tools/make_ocr_model_meta.py <目录>

<目录>/<模型>/inference.yml，<模型> 是下面 MODELS 里的名字。
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "python"))

from oi_tools.model_meta import ModelMeta  # noqa: E402

# 模型名和官方 ONNX 文件的 opset。
MODELS = {
    "PP-OCRv6_tiny_det": 14, "PP-OCRv6_tiny_rec": 11,
    "PP-OCRv6_small_det": 14, "PP-OCRv6_small_rec": 11,
    "PP-OCRv6_medium_det": 14, "PP-OCRv6_medium_rec": 11,
}


def dictionary(text: str) -> list[str]:
    """inference.yml 末尾的 character_dict。每行一个字，只会有不带引号和单引号两种写法。"""
    lines = text.split("character_dict:\n", 1)[1].split("\n")
    out = []
    for line in lines:
        if not line.startswith("  - "):
            break
        item = line[4:]
        if item.startswith("'") and item.endswith("'") and len(item) > 1:
            item = item[1:-1].replace("''", "'")
        if len(item) != 1:
            raise ValueError(f"unexpected dictionary entry: {line!r}")
        out.append(item)
    if len(set(out)) != len(out):
        raise ValueError("duplicate dictionary entries")
    return out


def make(name: str, text: str) -> ModelMeta:
    common = dict(name=name, license="Apache-2.0", color="bgr", onnx_opset=MODELS[name],
                  source=f"https://huggingface.co/PaddlePaddle/{name}_onnx")
    if name.endswith("_det"):
        # 归一化参数按 B、G、R 的顺序用，和官方一样。
        return ModelMeta(task="text_detect", architecture="pp-ocrv6-det", classes=["text"],
                         resize="keep_ratio", input_width=4000, input_height=4000, **common)
    # 槽位 0 是 CTC 的空白，最后一个是空格，官方的代码在读字表时加上。
    return ModelMeta(task="text_recognize", architecture="pp-ocrv6-rec", resize="fit_height",
                     input_width=3200, input_height=48, mean=[0.5] * 3, std=[0.5] * 3,
                     classes=["", *dictionary(text), " "], **common)


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    for name in MODELS:
        text = (Path(sys.argv[1]) / name / "inference.yml").read_text(encoding="utf-8")
        meta = make(name, text)
        meta.validate()
        data = {k: getattr(meta, k) for k in (
            "schema_version", "name", "task", "architecture", "license", "source", "input_width",
            "input_height", "input_channels", "color", "resize", "mean", "std", "onnx_opset",
            "classes")}
        out = ROOT / "third_party" / "pp-ocrv6" / name / "model.json"
        out.parent.mkdir(parents=True, exist_ok=True)
        # 字表有一万多个字，写成一行。
        rows = [f"  {json.dumps(k)}: {json.dumps(v, ensure_ascii=False)}" for k, v in data.items()]
        out.write_text("{\n" + ",\n".join(rows) + "\n}\n", encoding="utf-8")
        print(f"{out.relative_to(ROOT)}: {len(meta.classes)} classes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
