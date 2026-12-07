# ADR 0001：C++17 核心 + 插件，所有依赖允许闭源商用

- 日期：2026-12-07
- 状态：已接受（Max，2026-12-06）

## 决定

- 核心框架用 C++17，只依赖标准库；算法全部做成插件（C++ 动态库，或经嵌入式 Python 加载）。
- 项目以 Apache-2.0 开源，同时出闭源商用版；所有第三方组件必须允许闭源商用分发。
- 深度学习模型统一导出 ONNX，运行时按硬件选择 TensorRT / OpenVINO / ONNX Runtime。
- 软件主要部署在 Windows 工控机，开发在 macOS，CI 覆盖 Windows、macOS、Linux。
- 当前版本不做 3D。

## 依据

选型方案：<https://claude.ai/artifact/DLXqZDcyHHJ7mjiJ11tkcS>
