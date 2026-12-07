# OpenInspect

开源机器视觉标准检测软件：C++17 核心 + 可替换的算法插件，覆盖定位、亚像素测量、目标检测/分割、
无监督缺陷检测和 PLC 输出。所有依赖都允许闭源商用。

Open-source machine vision inspection software. C++17 core with pluggable C++/Python operators.
Licensed under Apache-2.0; every dependency permits closed-source commercial use.

> 状态：骨架阶段（v0.1.0）。目前只有核心框架、插件加载、许可证闸门和一个示例插件。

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
- [third_party/dependencies.json](third_party/dependencies.json)：第三方组件和许可证登记表

## 许可证

[Apache License 2.0](LICENSE)
