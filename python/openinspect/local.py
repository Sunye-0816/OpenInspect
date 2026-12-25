# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""在自己的电脑上试一个算子，不用打开软件，可以用编辑器断点调试。"""
from __future__ import annotations

import os
from pathlib import Path
from typing import Any

import numpy as np

from openinspect.codec import ImageReader, ImageWriter, decode_value, encode_outputs, encode_value
from openinspect.declare import Operator, ScriptError, create


def run_file(operator: type[Operator], *inputs: Any, **params: Any) -> dict[str, Any]:
    """跑一次，返回 {输出: 值}，检查和在软件里一样。

    inputs：按声明的顺序给每个输入，图像可以写图片文件的路径。params：参数，没写的用默认值。

        oi.run_file(DarkSpots, "a.png", threshold=90)
    """
    if len(inputs) != len(operator.inputs):
        names = ", ".join(port.name for port in operator.inputs)
        raise ScriptError(f"{operator.__name__} has {len(operator.inputs)} inputs: {names}")
    values = [
        _read_image(value) if port.type == "Image" and isinstance(value, (str, os.PathLike))
        else value
        for port, value in zip(operator.inputs, inputs, strict=True)
    ]
    # 和在软件里一样绕一圈：图只读，结果的写法不对就报错。
    images = ImageWriter()
    encoded = [
        encode_value(port.type, value, f'input "{port.name}"', images)
        for port, value in zip(operator.inputs, values, strict=True)
    ]
    reader = _through_memory(images)
    arguments = {
        port.name: decode_value(port.type, value, reader)
        for port, value in zip(operator.inputs, encoded, strict=True)
    }
    instance = create(operator, params)
    instance.init()
    images = ImageWriter()
    outputs = encode_outputs(operator, instance.run(**arguments), images)
    reader = _through_memory(images)
    return {
        port.name: decode_value(port.type, value, reader)
        for port, value in zip(operator.outputs, outputs, strict=True)
    }


def _through_memory(images: ImageWriter) -> ImageReader:
    buffer = bytearray(images.size)
    images.write(buffer)
    return ImageReader(buffer)


def _read_image(path: str | os.PathLike[str]) -> np.ndarray:
    import cv2  # 只有这里用，写脚本不一定要装 OpenCV

    # 不用 cv2.imread：它在 Windows 上打不开中文路径。
    data = np.frombuffer(Path(path).read_bytes(), np.uint8)
    image = cv2.imdecode(data, cv2.IMREAD_UNCHANGED)
    if image is None:
        raise ScriptError(f"{path} is not an image")
    return image
