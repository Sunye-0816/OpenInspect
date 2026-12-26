# OpenInspect

开源机器视觉标准检测软件：C++17 核心 + 可替换的算法插件，覆盖定位、亚像素测量、目标检测/分割、
无监督缺陷检测和 PLC 输出。所有依赖都允许闭源商用。

Open-source machine vision inspection software. C++17 core with pluggable C++ operators.
Licensed under Apache-2.0; every dependency permits closed-source commercial use.

> 状态：v0.1.0，开发中。已有核心框架、18 个插件（GigE Vision 和 USB3 Vision 相机、通过厂商的 GenTL 驱动接相机、标定换算、形状匹配、卡尺、找线找圆、几何测量、
> RF-DETR 检测和分割、D-FINE 检测、Dinomaly 和良品比对两种缺陷检测、读一维码和二维码、读文字、按个数和面积判定、按读到的内容判定、
> ONNX Runtime、OpenVINO 和 TensorRT for RTX 推理后端、Modbus TCP 输出，加一个示例插件）、检测服务 `oi_station`、
> 网页界面（能搭流程、标注图片、训练和转换模型）、运行记录、[OPC UA](docs/io-opcua.md) 和 [MES](docs/io-mes-http.md) 对接、
> [PLC 触发拍照](docs/io-plc-trigger.md)、网页和对接的加密连接、Windows 安装包。
> TensorRT 后端还没在真的 NVIDIA 显卡上试过，PLC 触发拍照还没接真的 PLC 试过。

## 快速开始

```sh
cmake --preset dev && cmake --build --preset dev && ctest --preset dev
./build/dev/bin/oi_cli build/dev/bin/plugins      # 列出算子
./build/dev/bin/oi_cli run tests/data/cli/count_bright.json tests/data/cli/bright6.pgm \
    --plugins build/dev/bin/plugins                # 用一张图片运行示例流程
```

Windows：`cmake --preset windows-msvc`，其余见 [AGENTS.md](AGENTS.md) 第 8 节。

## 文档

- [AGENTS.md](AGENTS.md)：开发约定（架构、目录、分支/PR、代码风格、许可证红线）
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)：核心框架说明
- [docs/train-models.md](docs/train-models.md)：用自己的图片标注、训练检测、分割和缺陷检测模型
- [docs/prepare-models.md](docs/prepare-models.md)：下载、转换权重，把模型放到工控机上用
- [docs/read-text.md](docs/read-text.md)：读图上的批号、日期、序列号，教字模，判对不对
- [docs/gpu-acceleration.md](docs/gpu-acceleration.md)：让模型在工控机的 NVIDIA 显卡上跑，装、检查、现场排查
- [third_party/dependencies.json](third_party/dependencies.json)：第三方组件和许可证登记表

## 许可证

[Apache License 2.0](LICENSE)
