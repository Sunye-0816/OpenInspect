# OpenInspect 开发约定（所有 AI 编码助手和人共同遵守）

OpenInspect 是一套开源的机器视觉标准检测软件：C++17 核心框架 + 可替换的算法插件（C++ 动态库），用户还能用 Python 写
自己的检测算子（任务 045，单独的进程里跑，见 `docs/adr/0002-python-operators-in-separate-processes.md`）。
本仓库以 Apache-2.0 开源发布，同时要基于它出**闭源商用版**。

参与者：**Max**（负责人，决定哪些 PR 能合并）、**Claude**（云端，通过 GitHub 分支和 PR 工作）、
**Antigravity** 和 **Codex**（都在 Max 的 Mac 本地）。Claude 和 Antigravity、Codex 不直接联系：协作只通过本仓库的
分支和 PR，Claude 给它们的指令由 Max 转达，所以一切约定都写在这个文件里。**开始任何工作前先读完本文件。**
本文件与任务单冲突时以本文件为准，与 Max 在 PR 或对话里的明确指示冲突时以 Max 为准。

## 1. 许可证红线（最重要，违反就不能合并）

1. **只允许能闭源商用的许可**：Apache-2.0、MIT、BSD-2/3-Clause、ISC、Zlib、BSL-1.0、MPL-2.0 等，
   完整清单在 `third_party/license_policy.json`。
2. **禁止**：AGPL、GPL、SSPL、任何"仅限非商用"（含 CC-BY-NC）、需要付费授权、或条款不明的代码、模型权重和数据集。
   已明确排除：Ultralytics（YOLOv5/v8/11/YOLO26，AGPL）、RF-DETR 检测的 XL/2XL（PML 付费；分割的
   XL/2XL 是 Apache-2.0，不在此列）、DEIMv2（非商用）、D-FINE 的 Objects365 预训练权重（数据集条款不明）。
   不要 `import`、不要复制其代码、不要拿它们的权重做初始化。
3. **LGPL**（如 Aravis）只能动态链接，并随发行版附 LGPL 文本。
4. **只能用于工具链**：SAM 3（Meta SAM License）只能用于标注工具，不能进产线推理。
   NVIDIA CUDA 库（闭源，免费，可以商用，不许单独转发）只能由训练电脑自己从 PyPI 或它的镜像下载，不进仓库和安装包。
5. **公开数据集**（MVTec AD、VisA 等多为非商用）只能用于评估和基准测试，不能用来训练随产品发布的模型，也不提交进仓库。
6. 引入任何新的第三方库、运行时或模型权重之前，**先**在 `third_party/dependencies.json` 登记（名称、SPDX 许可证、
   使用方式、来源链接），再写代码。拿不准许可证就登记为 `pending` 并在 PR 里问 Max，不要先用再说。
7. 每个插件在 `OperatorInfo::license` 里如实声明它自己**以及它链接或加载的所有东西**的许可证（SPDX 表达式）。
   核心的 `Registry` 会拒绝不合规的插件。用户自己写的 Python 算子不随产品发布，没写许可证时按 `LicenseRef-User-Script` 算；
   这个名字只能给用户的脚本用，我们自己写的示例和模板照旧是 Apache-2.0。
8. 每个源文件开头两行固定为：
   ```
   // Copyright 2026 The OpenInspect Authors
   // SPDX-License-Identifier: Apache-2.0
   ```
   （Python 用 `#`，CSS 用 `/* */`）。复制进来的第三方代码放在 `third_party/<名称>/`，保留原版权声明和 LICENSE；
   上游文件没写版权声明、但代码来自别的项目时，在同目录加 `NOTICE.md` 写明来源和许可证。
   第三方源码用 `oi_add_third_party_library`（`cmake/OiThirdParty.cmake`）编译，不要为了消警告去改它；
   C 写的（如 SQLite）照原样按 C 编译，根 `CMakeLists.txt` 已经启用了 C。本项目自己的代码一律用 C++17。
9. **闭源商用版的代码不进本仓库。** 商用专有插件放在另一个私有仓库，以插件形式依赖本仓库发布的核心，
   许可证声明为 `LicenseRef-OpenInspect-Commercial`。
10. 提交前运行 `python3 tools/check_licenses.py`，CI 也会跑。它检查上面第 1、6 条、第 2 条里禁用的包和代码片段，
    以及第 8 条的 SPDX 那一行；第 7 条由核心的 `Registry` 在加载插件时检查。

## 2. 架构

处理链（每层都是可替换插件，当前版本不做 3D）：

```
采集 → 预处理/标定 → 粗定位 → 亚像素精定位 → 检测/分割 → 缺陷 → 测量判定 → 输出(PLC/MES)
                                 ↑ 深度学习模型共用一个推理后端插件（TensorRT / OpenVINO / ONNX Runtime）
```

| 层 | 首选 | 备选 | 许可证 |
|---|---|---|---|
| 采集 | Aravis 直连 GigE Vision、USB3 Vision 相机（动态链接） | 相机厂商自带的 GenTL 驱动 `.cti`（用户自己装，不随产品发布；不用 GenICam 官方运行库，它的许可证不在白名单） | LGPL-2.0-or-later |
| 预处理与标定 | OpenCV | | Apache-2.0 |
| 亚像素精定位 | shape_based_matching subpixel 分支 | OpenCV cornerSubPix 等 | BSD-2-Clause |
| 检测 | RF-DETR-L（小设备用 S/N；官方预训练权重只用于开发测试，不随产品发布） | D-FINE N/S（没有显卡时更快；从 COCO 权重开始训练） | Apache-2.0 |
| 分割 | RF-DETR-Seg（官方预训练权重只用于开发测试，不随产品发布） | | Apache-2.0 |
| 缺陷 | anomalib 的 Dinomaly（Dinomaly2 还是预览版，先不用） | PatchCore，特征用 DINOv2（良品少、要快时用） | Apache-2.0 |
| 读码（一维码、二维码） | ZXing-C++，外面加找斜条码、点阵码的步骤 | | Apache-2.0 AND BSD-3-Clause |
| 文字识别 | PP-OCRv6（百度官方 ONNX，随产品发布） | 自研字模匹配 `read.ocr_font`（固定字体） | Apache-2.0、本仓库 |
| 测量与判定 | 自研规则引擎 | | 本仓库 |
| 推理后端 | 有 NVIDIA 显卡（GTX 16、RTX 20 系列以后）用 TensorRT for RTX，否则 OpenVINO，兜底 ONNX Runtime | | 见 dependencies.json |

关键原则：

- **核心不依赖任何第三方库**（包括 OpenCV）。`oi::Image` 是自有结构，插件内部用零拷贝的 `cv::Mat` 视图转换。
- 亚像素精定位只用传统几何算法，深度学习只负责"在哪、是什么、有没有缺陷"。
- 训练（PyTorch）和运行完全分离：`python/oi_tools` 负责训练和导出 ONNX（opset ≥ 17）+ `model.json`，
  工控机上不装 PyTorch。装了训练环境的训练电脑上，由 `oi_station` 按界面的操作启动训练，仍然是单独的进程，
  服务和插件里不嵌 Python。用户用 Python 写的算子也一样，每个都在自己的进程里跑：脚本崩溃、卡死不影响服务。
- 一次检测的数据放在 `oi::Context` 里，键名为 `<节点ID>.<端口名>`，如 `locate.pose`。
- 流程用有向无环图描述，存成 JSON（格式见 `docs/ARCHITECTURE.md` 的“流程 JSON”）。
- 不在插件边界抛异常，一律返回 `oi::Status`。
- 算子实例不是线程安全的；每个流水线线程持有自己的实例。

方案全文（选型理由、精度数据、路线图）：<https://claude.ai/artifact/DLXqZDcyHHJ7mjiJ11tkcS>

## 3. 契约文件（改动要单独提 PR，写明原因，由 Max 批准）

| 文件 | 约定的内容 |
|---|---|
| `core/include/oi/*.h` | 数据结构、算子接口、推理后端接口、插件 ABI |
| `core/src/license_policy.cpp` + `third_party/license_policy.json` | 许可证白名单（两处必须一致） |
| `third_party/dependencies.json` | 第三方组件登记表 |
| `python/oi_tools/model_meta.py` + `core/include/oi/model_meta.h` | `model.json` 格式，C++ 和 Python 共用（两处必须一致） |
| `AGENTS.md`、`CLAUDE.md`、`.github/`、根 `CMakeLists.txt`、`vcpkg.json`、`cmake/OiOnnxRuntime.cmake`、`cmake/OiOpenVINO.cmake`、`cmake/OiTensorRT.cmake`、`cmake/OiAravis.cmake`、`cmake/OiOpenSSL.cmake`、`cmake/OiInstall.cmake`、`cmake/OiTrainingTools.cmake`、`cmake/OiOcrModels.cmake`、`cmake/OiPythonRuntime.cmake`、`cmake/vcpkg-triplets/`、`cmake/vcpkg-ports/` | 协作规则、CI、构建和安装规则、ONNX Runtime、OpenVINO、TensorRT for RTX、OpenSSL、uv、文字识别模型和 Python 运行环境的版本和 SHA256、LGPL 库的链接方式 |
| `docs/api/service-api.md` | 检测服务 `oi_station` 的 HTTP 和 WebSocket 接口，服务和界面共用 |
| `ui/package.json`、`ui/package-lock.json`、`ui/.npmrc` | 界面的 npm 依赖和版本（同 `vcpkg.json`：加依赖、升版本都单独提契约 PR） |

- 契约改动**不要**混在功能 PR 里。功能做到一半发现契约不够用，先停下，单独开一个"契约变更"PR，
  标题以 `[契约]` 开头。
- 不兼容地改了 `types.h`、`operator.h`、`inference.h`、`camera.h`、`registry.h`、`calibration.h`、`net.h`、`status.h`，
  要把 `plugin_api.h` 里的 `OI_PLUGIN_ABI_VERSION` 加一。

## 4. 目录分工

| 路径 | 内容 |
|---|---|
| `core/` | 核心框架：数据结构、算子接口、注册表、插件加载、许可证闸门。共享库 `oi_core` |
| `plugins/<名称>/` | 每个插件一个目录，编译成 `oi_plugin_<名称>.dll/.dylib/.so`。`example_threshold` 是模板 |
| `plugins/common/` | 插件共用的代码（不是插件）。`oi/cv_bridge.h`：`oi::Image` 与 `cv::Mat` 零拷贝互转，CMake 目标 `oi::cv_bridge`；`oi/cv_imgio.h`：按 UTF-8 路径读写图片，目标 `oi::cv_imgio`；`oi/model_input.h`：按 `model.json` 把 `oi::Image` 预处理成模型输入张量（深度学习算子共用），目标 `oi::model_input`；`oi/text_region.h`：读码、OCR 共用的搜索区域和结果排序，目标 `oi::text_region`；`oi/ocr_font_file.h`：读写字模文件（`read.ocr_font` 和 `oi_station` 共用），目标 `oi::ocr_font_file`；`oi/modbus_tcp.h`：Modbus TCP 客户端（`io.modbus_tcp` 和 `oi_station` 共用），目标 `oi::modbus_tcp`；`oi/camera_pixels.h`：相机的像素格式转成 `oi::Image`，目标 `oi::camera_pixels`；`oi/genicam_features.h`：用 Aravis 读写相机参数（两个相机插件共用），目标 `oi::genicam_features`；Eigen 用 `oi::eigen` |
| `apps/` | 可执行程序。`oi_cli`：列出算子，跑流程（`run`）、测耗时（`bench`），标定（`calibrate`），相机列表和取图（`cameras`、`grab`），按工位文件连续运行（`live`）。`oi_station`：检测服务，按工位文件连续检测，同时提供界面用的 HTTP 和 WebSocket 接口（`docs/api/service-api.md`），也用命令行管登录账号，按数据目录的 `integration.json` 开 OPC UA 服务器、把结果推给 MES、从 PLC 收拍照信号；用法见 ARCHITECTURE.md 的“检测服务 oi_station” |
| `apps/python_host/` | 跑 Python 算子的代码（任务 045 起），静态库，`oi_cli` 和 `oi_station` 共用：起停脚本的进程、用共享内存传图、把脚本登记成算子 |
| `ui/` | 界面：React + TypeScript 写的网页，Vite 编译成静态文件，由 `oi_station --ui-dir` 给出，浏览器打开（任务 023 起）。只通过 `docs/api/service-api.md` 的接口连服务 |
| `python/oi_tools/` | 训练、导出、`model.json`。依赖写在 `python/pyproject.toml` 的可选依赖里 |
| `python/openinspect/` | Python 算子用的包（任务 045 起）：脚本里 `import openinspect as oi` 用的接口，和跑脚本的那一头。只用标准库和 numpy |
| `tests/` | C++ 测试（零依赖的迷你框架，退出码 = 失败数） |
| `third_party/` | 许可证策略、依赖登记表、需要直接带源码的第三方代码 |
| `tools/` | 脚本：`check_licenses.py` 等 |
| `cmake/` | 构建和安装规则：插件和第三方库的 CMake 函数、ONNX Runtime、OpenVINO、TensorRT for RTX、Aravis、OpenSSL、训练工具、文字识别模型的接入，vcpkg 的三元组和改过的 port |
| `packaging/` | 安装包。`windows/`：NSIS 安装程序、加账号脚本和示例工位 |
| `docs/` | `ARCHITECTURE.md`、Windows 安装指南 `install-windows.md`、模型准备指南 `prepare-models.md`、对接说明 `io-modbus-tcp.md`、`io-plc-trigger.md`、`io-opcua.md`（PLC）和 `io-mes-http.md`（MES）、决策记录 `adr/`、任务单 `tasks/`、检测服务接口 `api/` |
| `models/` | 只放说明。模型文件不提交 |

插件命名：`<层>.<算法>`，如 `acquire.aravis`、`acquire.gentl`、`locate.shape_match`、`detect.rf_detr`、`segment.rf_detr`、
`anomaly.dinomaly`、`read.code`、`read.ocr`、`read.ocr_font`、`judge.detections`、`judge.text`、`infer.openvino`、`io.modbus_tcp`。目录名用下划线：`plugins/locate_shape_match/`。
Python 算子的名字是 `python.<脚本的文件名>`，C++ 插件不能用 `python.` 开头。

## 5. 任务怎么分

- 任务单在 `docs/tasks/NNN-标题.md`，模板见 `docs/tasks/000-template.md`。任务单由 Max 或 Claude 起草，
  **由 Max 指定负责人**（`claude`、`antigravity` 或 `codex`）；Max 没有指定的，由 Claude 按下面的默认分工安排。
- 只做指派给自己的任务单。任务单没写到的事不要顺手做；发现任务单本身有问题，在 PR 里写出来。
- 默认分工（Max 可随时调整）：
  - **Claude**：规划（起草任务单、把任务拆成 PR、决定哪件给 Antigravity 哪件给 Codex、给它们写指令）、
    架构和契约、许可证审查、跨平台 CI、代码审查。契约 PR 由 Claude 写；
    小修复由 Claude 写，或者写成指令派给 Antigravity、Codex。
  - **Antigravity**、**Codex**：承担主要的编码，各自实现分派给自己的核心框架、插件、界面和工具，在 Mac 上跑通并
    提 PR；真实图片和相机的联调。两个同时干活时各用各的目录（Codex 用单独的 git 工作树），不碰对方的分支。
  - **Max**：定需求、指派任务、批准契约改动、审查并合并 PR（可以授权 Claude 合并，见第 6 节）、
    Windows 工控机上的联调。
- 一个任务可以拆成几个 PR、分给几个人；每个 PR 只有一个负责人、一个分支。

## 6. 分支和 PR

1. `main` 只能通过 PR 合并，合并方式为 squash，**由 Max 合并，或由 Claude 按 Max 的授权合并**（见第 9 条）。
   任何人（包括 AI）不直接推送 `main`。
2. 分支名：`<作者>/<任务号>-<简短英文>`，作者为 `claude`、`agy`（Antigravity）、`codex` 或 `max`。
   例：`agy/003-shape-match-plugin`、`codex/026-recorder`、`claude/004-flow-json`。没有任务单的小修复用
   `<作者>/fix-<简短英文>`。
3. 开始工作前：`git fetch origin`，从最新的 `origin/main` 拉分支。PR 合并前如果 `main` 有更新，
   用 `git rebase origin/main` 更新自己的分支（只改写**自己**的分支）。
4. **不要往别人的分支推送**，也不要改写别人的提交。要改别人 PR 里的东西：在 PR 里评论，
   或者基于它另开一个分支和 PR。
5. 一个 PR 只做一件事；除生成文件外尽量不超过约 600 行改动，太大就拆。
6. PR 描述按 `.github/pull_request_template.md` 填写，PR 描述就是工作报告：做了什么、在哪个平台验证过、
   还剩什么、需要 Max 决定什么。
7. CI 全绿才能请求合并。不允许为了让 CI 变绿而删除、跳过或放宽测试。PR 上只跑 Windows 和 Linux；macOS 的编译和测试
   （`.github/workflows/macos.yml`）在合并后跑，不挡合并。谁合并的谁看 `main` 上的 macOS 结果：
   - 编译或测试真的报错：马上开 PR 修，并告诉 Max。
   - 没分到机器被取消（日志写 not acquired by Runner）：等整轮结束后重跑失败的作业；已经有更新的 macOS 运行时不重跑，
     看最新那次。
   - 连续合并时排队的只留最新一次，中间被取消的不用管。
   - 改了平台相关的代码、想合并前先看 macOS 时，可以在分支上手动跑一次，办法写在 `macos.yml` 开头。
8. 提交信息用英文，格式 `<类型>(<范围>): <说明>`，类型为 `feat`、`fix`、`refactor`、`test`、`docs`、
   `build`、`ci`、`chore`。例：`feat(locate): add shape matching plugin`。
9. 审查和合并：Antigravity 和 Codex 写的 PR 由 Claude 审（在 PR 里评论“合并前需要改的”和“建议”），改好、
   CI 全绿后由 Claude 合并，合完告诉 Max。Claude 写的 PR 由 Max 审，Max 批准后由 Claude 合并（Max 可以对一个任务
   预先批准“CI 全绿就合并”）。改了契约文件（第 3 节）的 PR，不管谁写的，都要 Max 单独批准。

## 7. 不要提交的东西

编译产物（`build/`，界面的 `ui/node_modules/`、`ui/dist/`、`ui/test-results/`）、
模型文件（`.onnx`、`.pt`、`.pth`、`.engine` 等）、数据集和产线图片、虚拟环境、IDE 个人配置、任何密钥。
测试用的小图片（单张 < 200 KB、合计 < 2 MB）可以放在 `tests/data/`，必须是自己拍摄或合成的。

## 8. 编译和测试

开发在 Mac 上，产品主要跑在 Windows 上，CI 在 PR 上编译 Windows 和 Linux，合并后在 `main` 上再编译 macOS。

```sh
# Mac / Linux（需要 CMake ≥ 3.21、Ninja、Xcode 命令行工具或 GCC）
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
./build/dev/bin/oi_cli build/dev/bin/plugins      # 列出插件提供的算子

# Python 工具
python3 -m pip install -e "python[dev]"
ruff check python tools
python3 -m pytest -q python/tests

# 许可证检查（每次提交前）
python3 tools/check_licenses.py
```

```bat
:: Windows（Visual Studio 2022 或更新版本，预设会自动选用本机最新的 Visual Studio）
cmake --preset windows-msvc
cmake --build --preset windows-msvc
ctest --preset windows-msvc
```

**需要 OpenCV 的部分**：依赖 OpenCV（以及 Eigen）的插件和测试只在 `OI_WITH_OPENCV=ON` 时编译，
OpenCV 和 Eigen 都由 vcpkg 提供。
用带 `-opencv` 的预设：

```sh
# 只需做一次：安装 vcpkg，并把 VCPKG_ROOT 写进 ~/.zshrc
git clone https://github.com/microsoft/vcpkg ~/vcpkg
~/vcpkg/bootstrap-vcpkg.sh -disableMetrics
export VCPKG_ROOT=~/vcpkg
# 没有 Homebrew 的 Mac 还需要 pkg-config（vcpkg 处理部分库时要用），例如
# python3 -m pip install --user pkgconf（自带 pkg-config 命令，确认它在 PATH 里），或自己编译 pkgconf

cmake --preset dev-opencv          # 第一次会从源码编译 OpenCV，需要十几到几十分钟，之后走缓存
cmake --build --preset dev-opencv
ctest --preset dev-opencv
```

Windows 上把 `VCPKG_ROOT` 设成 vcpkg 目录，用 `windows-msvc-opencv` 预设。

- OpenCV 版本由 `vcpkg.json` 的 `builtin-baseline` 固定（目前 OpenCV 4.14.0、Eigen 5.0.1），启用的模块和特性
  也写在 `vcpkg.json` 的 `opencv` feature 里，图片格式支持 PNG、JPEG 和 BMP/PGM/PPM 等内置格式。
  插件用 `oi::cv_bridge` 和 `opencv_<模块>` 目标链接，例如
  `oi_add_plugin(locate_shape_match SOURCES ... LIBS oi::cv_bridge opencv_imgproc)`。
- 按路径读写图片用 `oi/cv_imgio.h` 的 `readImageFile` / `writeImageFile`（链接 `oi::cv_imgio`），不要直接用
  `cv::imread` / `cv::imwrite`：它们在 Windows 上打不开中文路径。
- 链接了 `opencv_imgcodecs`（包括通过 `oi::cv_imgio`）的插件，`OperatorInfo::license` 里要加上
  `libpng-2.0 AND IJG`（PNG、JPEG 编解码库 libpng、libjpeg-turbo，macOS 和 Linux 上是静态链接进插件的）。
- 需要 Eigen 时链接 `oi::eigen`（它定义了 `EIGEN_MPL2_ONLY`），不要直接链接 `Eigen3::Eigen`，也不要改 Eigen 的源码。
- 需要新的 OpenCV 模块或特性、升级版本、新增 vcpkg 依赖：先登记 `dependencies.json`，再单独提契约 PR 改 `vcpkg.json`。

**需要 ONNX Runtime 的部分**：推理后端插件和相关测试只在 `OI_WITH_ONNXRUNTIME=ON` 时编译
（`cmake --preset dev -DOI_WITH_ONNXRUNTIME=ON`）。配置时 `cmake/OiOnnxRuntime.cmake` 下载 ONNX Runtime
官方预编译包（目前 1.32.0；只有 Windows x64、macOS arm64（macOS 14 以上）、Linux x86_64 和 aarch64），
校验 SHA256 后解压。

- 插件链接 `oi::onnxruntime_headers`（只有头文件），**不链接** ONNX Runtime 的库；用
  `oi_copy_onnxruntime_runtime(<插件目标>)` 把动态库和 LICENSE、ThirdPartyNotices.txt、Privacy.md 复制到插件旁边的 `onnxruntime/`。
- 官方包默认打开遥测。插件必须先调用 `oi::setEnvironmentVariable("ORT_DISABLE_TELEMETRY", "1")`，再用
  `oi::loadLibrary` 按完整路径加载 `onnxruntime/` 里的动态库（都在 `oi/platform.h`）。不要依赖系统路径：
  Windows 的 System32 里有同名的旧版本。
- 离线编译：把解压好的官方包目录传给 `-DOI_ONNXRUNTIME_ROOT=<目录>`。升级版本：改 `cmake/OiOnnxRuntime.cmake`
  的版本号和 SHA256，同时更新 `third_party/dependencies.json`，单独提契约 PR。

**需要 OpenVINO 的部分**：推理后端插件和相关测试只在 `OI_WITH_OPENVINO=ON` 时编译
（`cmake --preset dev -DOI_WITH_OPENVINO=ON`，可以和 `OI_WITH_ONNXRUNTIME` 同时打开）。配置时 `cmake/OiOpenVINO.cmake`
从 PyPI 下载 Intel 发布的 openvino wheel（目前 2026.5.0；Windows x64、macOS arm64、Linux x86_64 和 aarch64），
校验 SHA256 后只解压 C 接口头文件、要用的运行库和许可证，不用其中的 Python 部分。

- 插件链接 `oi::openvino_headers`（只有 C 接口头文件），**不链接** OpenVINO 的库，也**不用** C++ 接口
  （C++ 接口跨不同编译器、Debug 和 Release 运行库时不能混用）；用 `oi_copy_openvino_runtime(<插件目标>)`
  把运行库和许可证复制到插件旁边的 `openvino/`，运行时用 `oi::loadLibrary` 按完整路径加载其中的
  C 运行库（文件名是宏 `OI_OPENVINO_C_LIBRARY_NAME`），再用 `oi::findSymbol` 取函数。
- Windows 上读模型这类带路径的调用用宽字符版本（如 `ov_core_read_model_unicode`），中文路径才稳妥；
  `oi_openvino_runtime_tests` 就是这样读中文目录里的模型的。
- 离线编译：把解压好的 wheel 目录（里面有 `openvino/` 和 `openvino-<版本>.dist-info/`）传给
  `-DOI_OPENVINO_ROOT=<目录>`。升级版本：改 `cmake/OiOpenVINO.cmake` 的版本号、下载地址和 SHA256，
  同时更新 `third_party/dependencies.json`，单独提契约 PR。

**需要 TensorRT for RTX 的部分**：`infer.tensorrt` 插件和用真运行库的测试只在 `OI_WITH_TENSORRT=ON` 时编译
（`cmake --preset dev -DOI_WITH_TENSORRT=ON`，只有 Windows x64、Linux x86_64，Mac 上编不了）。配置时 `cmake/OiTensorRT.cmake`
从 NVIDIA 官网下载开发包（目前 1.8.2.18，约 83 MB），校验 SHA256 后取出头文件。插件里不碰显卡的部分（`oi_infer_tensorrt_impl`）
不用开发包，各平台总是编译，用假的显卡接口测试。

- 开发包和运行库是 NVIDIA 的，免费但不开源：不进仓库、不进安装包，CI 不缓存、不传成 artifact，头文件的内容不打进日志。打开这个选项
  就表示接受它的协议。没有 NVIDIA 书面同意不能公布性能数据，所以测出来的速度不写进仓库和 PR。
- 插件链接 `oi::tensorrt_headers`（只有头文件），**不链接**运行库。运行库由用户自己下载，在界面的“显卡加速”里装，插件按完整路径加载。
  开发包里的运行库（`OI_TENSORRT_RUNTIME_DIR`）只给测试用，不复制、不安装。
- 开源的 TensorRT 的头文件和它不一样，不能换着用。
- 离线编译：把解压好的开发包（里面有 `include/`）传给 `-DOI_TENSORRT_ROOT=<目录>`。升级版本：改 `cmake/OiTensorRT.cmake` 的版本号、
  文件名和 SHA256，`apps/oi_station/acceleration.cpp` 里运行库的版本和 SHA256 也要一起换，同时更新 `third_party/dependencies.json`，
  单独提契约 PR。

**需要相机（Aravis）的部分**：相机驱动插件和相关测试只在 `OI_WITH_ARAVIS=ON` 时编译。用带 `-camera` 的预设，
它同时打开 OpenCV：

```sh
cmake --preset dev-camera          # macOS、Linux 上三元组和 dev-opencv 不同，第一次会把 OpenCV 也重新编译一次
cmake --build --preset dev-camera
ctest --preset dev-camera
```

Windows 上用 `windows-msvc-camera` 预设。

- Aravis 0.8（LGPL-2.0-or-later）和它依赖的 GLib 等来自 `vcpkg.json` 的 `camera` 特性，支持 GigE Vision 和 USB3 Vision
  （USB3 用 libusb；macOS 上不带 USB3，因为没有 Homebrew 的 Mac 编不了 libusb）。LGPL 只能动态链接：Windows 上本来就是 DLL；
  macOS、Linux 上由 `cmake/vcpkg-triplets` 里的三元组把 Aravis、GLib、libintl、libiconv、libusb 编成动态库，其余库照旧静态链接。配置时 `cmake/OiAravis.cmake`
  会检查，`oi_aravis_runtime_tests` 运行时再查一次。
- Aravis 用 `cmake/vcpkg-ports/aravis` 里的 port：和 vcpkg 自带的一样，只多两个补丁，修 USB 设备读不到描述符时崩溃、
  电脑很忙时 USB 相机取着取着就没有图的问题。
  升级 vcpkg 的 `builtin-baseline` 时要和新的 port 对一遍，做法写在它的 `portfile.cmake` 开头。
- 插件链接 `oi::aravis`（`#include <arv.h>`；带 USB3 时还有 `<libusb.h>`），不要自己用 pkg-config 或 `find_library` 找 Aravis、libusb。
- 链接了 Aravis 的插件声明的许可证至少要有
  `Apache-2.0 AND LGPL-2.0-or-later AND LGPL-2.1-or-later AND LGPL-2.1-only AND MIT AND BSD-3-Clause AND Zlib`
  （插件自己、Aravis、GLib、libintl、libiconv、libusb、libxml2、libffi、pcre2、zlib），用到 OpenCV 再加上它的许可证。
- `acquire.gentl` 在运行时加载相机厂商的 GenTL 驱动（`.cti`），许可证还要加 `LicenseRef-GenTL-Producer`。`.cti` 不进仓库、不进安装包；
  GenTL 的声明照公开标准自己写，不复制 GenICam 官方的 `GenTL.h`。
- 发行版要带上这些动态库和它们的许可证文本（`vcpkg_installed/<三元组>/share/<库名>/copyright`），让用户能
  换掉这些库。
- Linux 上要先装 `sudo apt-get install bison autoconf autoconf-archive automake libtool`：vcpkg 编译 GLib 时要先编译 gettext 的
  命令行工具，它需要 bison；libusb 的配置脚本用后面几个生成。这些工具是 GPL，只在编译机上运行，不链接、不分发。

**需要加密的部分（OpenSSL）**：`oi_station` 的 HTTPS（网页、发给 MES）和 OPC UA 加密只在 `OI_WITH_OPENSSL=ON` 时编译
（`cmake --preset dev -DOI_WITH_OPENSSL=ON`）；不打开时照样能编，接口和界面写明这个版本不带加密。配置时 `cmake/OiOpenSSL.cmake` 下载
conda-forge 编好的 OpenSSL（目前 3.5.10，长期支持版；Windows x64、macOS arm64、Linux x86_64 和 aarch64），校验 SHA256 后取出头文件、
动态库和许可证。

- 只有 `apps/oi_station` 和它的测试能用，链接 `oi::openssl`；核心和插件不用。用到 OpenSSL 的代码集中在少数几个 `.cpp` 里，头文件不露出它的类型。
- 动态链接，两个动态库装在 `oi_station` 旁边，许可证装进 `licenses/openssl/`。
- 不用 OpenSSL 里收 `FILE*` 的函数（Windows 上要和它用同一个运行库），读写文件用自己的代码，再从内存解析。
- open62541 的加密在 `apps/oi_station/open62541_openssl.c` 里打开，不改它的源码。
- 离线编译：把解开的 conda 包目录传给 `-DOI_OPENSSL_ROOT=<目录>`。升级版本：改 `cmake/OiOpenSSL.cmake` 的版本号、编号和 SHA256，
  同时更新 `third_party/dependencies.json`，单独提契约 PR。3.5.x 出安全补丁就跟着升级。

**界面（`ui/`）**：需要 Node.js 22.12 以上（CI 用 26 LTS）。界面是网页，和平台无关，CI 只在 Linux 上编译和测试。

```sh
cd ui
npm ci                  # 按锁文件装依赖；ui/.npmrc 设了不运行依赖包的安装脚本
npm run build           # 编译到 ui/dist/，用 oi_station <工位文件> --plugins <目录> --ui-dir ui/dist 打开
npm run dev             # 开发：Vite 把 /api（含 WebSocket）转给本机默认端口上的 oi_station
npm run typecheck       # 类型检查
npm run format          # Prettier 格式化（CI 跑 npm run format:check）
npm run test:unit       # 单元测试（Playwright，不开浏览器）
npm run e2e             # 端到端测试：起 build/dev 里的 oi_station，第一次先 npx playwright install chromium
```

- 加 npm 依赖、升版本：先登记 `third_party/dependencies.json`，再单独提契约 PR 改 `ui/package.json` 和锁文件，
  版本写死。`python3 tools/check_licenses.py` 会按锁文件检查每个包（含间接依赖）的许可证。
- 随产品发布的只有 `npm run build` 编出的 `ui/dist/`；Node.js、Vite、TypeScript、Playwright 都只在编译机上用，
  工控机上不装 Node.js。
- 界面不带字体文件，用系统字体（Windows 上是微软雅黑）；CI 为了截图装的中文字体不分发。
- Mac 上没有 Homebrew 时，从 nodejs.org 下载 macOS 的 `.tar.gz` 包解压到用户目录，把里面的 `bin` 加进 `PATH`。

**训练工具（装训练环境用）**：打开 `OI_WITH_TRAINING_TOOLS=ON` 后，`cmake --install` 多装一个 `training/`（组件 `training`）：
`python/oi_tools` 和 uv。`oi_station --training-tools <这个目录>` 才能在界面里装训练环境，只给训练电脑，工控机不装。

- uv 由 `cmake/OiTrainingTools.cmake` 从 PyPI 下载官方 wheel、校验 SHA256（目前 0.14.0；Windows x64、macOS arm64、Linux x86_64）。
  升级版本：改这个文件的版本号、下载地址和 SHA256，同时更新 `third_party/dependencies.json`，单独提契约 PR。
- 训练环境里装哪些包写死在 `python/oi_tools/training_packages.json`（版本、大小、SHA256），用
  `python3 tools/update_training_packages.py` 按 `python/pyproject.toml` 生成，不手改。
- `python/oi_tools` 里训练程序要用的文件只放 `.py` 和 `.json`，别的不会装出去。

**文字识别的模型（PP-OCRv6）**：打开 `OI_WITH_OCR_MODELS=ON` 后，配置时 `cmake/OiOcrModels.cmake` 从百度在 Hugging Face 上的官方仓库
下载 6 个 ONNX（约 176 MB）、校验 SHA256，和 `third_party/pp-ocrv6/` 里的 `model.json` 一起放到 `bin/plugins/ocr_models/<模型>/`
（组件 `ocr`）。打安装包、要用真模型试的时候才打开；测试用很小的假模型，不需要它。

- 模型文件不提交。Max 只批准了这 6 个文件（下载验证、随产品发布），换别的版本或模型要重新问。
- 离线编译：把 `<模型>.onnx` 放进 `-DOI_OCR_MODELS_DOWNLOAD_DIR=<目录>`。升级版本：改 `cmake/OiOcrModels.cmake` 的提交号和 SHA256，
  用 `python3 tools/make_ocr_model_meta.py` 重新生成 `model.json`，同时更新 `third_party/dependencies.json`，单独提契约 PR。

**Python 算子的运行环境**：打开 `OI_WITH_PYTHON=ON`（`cmake --preset dev -DOI_WITH_PYTHON=ON`）后，配置时 `cmake/OiPythonRuntime.cmake`
下载 CPython（python-build-standalone，目前 3.12.16）和 numpy 2.5.5、opencv-python-headless 5.1.0.95 的官方包、校验 SHA256，拼成
`bin/python/runtime/`，`oi_cli` 和 `oi_station` 从自己旁边找它（Windows x64、macOS 15 以上 arm64、Linux x86_64 和 aarch64）。

- 不打开也照样编、照样测（用假的 Python；电脑上的 `python3` 带 numpy 时再用它测一遍）。开发时不想下载，就用 `--python <解释器>`
  指定自己的，要有 numpy。
- 跑脚本的进程和 C++ 之间的消息写在 `python/openinspect/worker.py` 开头，两边要一起改，不兼容时 `protocol` 加一。
  `python/openinspect` 只用标准库和 numpy，只放 `.py`。只有装另外的包的 `packages.py` 用运行环境里 pip 带的 `packaging`，升级 Python 时一起测。
- 只有 Windows 上装出去（组件 `python`）：macOS、Linux 的 OpenCV 包里有没看过许可证的动态库，只给开发和测试用。
- 离线编译：把三个包按原名放进 `-DOI_PYTHON_DOWNLOAD_DIR=<目录>`。升级版本：改 `cmake/OiPythonRuntime.cmake` 的版本号、地址和
  SHA256，对一遍新的包里带了什么（`third_party/cpython/NOTICE.md`），同时更新 `third_party/dependencies.json`，单独提契约 PR。
  numpy、OpenCV 和训练环境（`python/oi_tools/training_packages.json`）用同一个版本，一起升。

**装出来（`cmake --install`）**：`cmake --install <编译目录> --prefix <目录>`（Visual Studio 这类多配置生成器再加
`--config Release`）得到和编译目录里 `bin/` 一样的程序目录，外加 `ui/` 和 `licenses/`。Windows 安装包从这里取文件。
规则在 `cmake/OiInstall.cmake`，说明见 `docs/ARCHITECTURE.md` 的“安装目录”。

- 用 `oi_add_plugin` 编的插件自动装进 `bin/plugins/`。只属于某个可选组件的插件写 `COMPONENT camera`（或
  `onnxruntime`、`openvino`、`tensorrt`），默认是 `core`。
- 插件旁边要带的运行库和许可证（像 `onnxruntime/`、`openvino/`），在编进来的那个 `cmake/*.cmake` 里一起写 `install()`。
- `third_party/<名称>/` 下的 `LICENSE*`、`LICENCE*`、`COPYING*`、`NOTICE*` 和 `LICENSES/` 自动装进 `licenses/<名称>/`。
- vcpkg 的包只有在 `third_party/dependencies.json` 里登记为随程序带（`kind` 为 `cpp`，`use` 为 `link-static` 或
  `link-dynamic`）时，许可证才装进 `licenses/vcpkg/<包>/`，所以登记时 `name` 要和 vcpkg 的包名一样。
- CTest 的 `oi_install_tree` 会装一遍，检查文件齐、测试用的东西没装进去、装好的 `oi_cli` 能加载装好的全部插件。

**跨平台规则**：

- 核心和插件只用标准 C++17 和已登记的跨平台库。核心的平台相关代码集中在 `core/src/` 里用 `#if defined(_WIN32)` 隔开；
  应用自己要用的系统功能（Windows 服务、关回显读密码等）放在 `apps/` 下各应用自己的目录里；插件里只允许为调用
  第三方库的宽字符路径接口这样隔开。
  插件要联网用核心的 `oi/net.h`（TCP 连接和监听），不直接调用系统的 socket API；要加载别的动态库、
  找自己所在的目录、设置环境变量，用核心的 `oi/platform.h`。
- 路径一律用 `std::filesystem` 和 UTF-8（Windows 上中文路径很常见）。
- 不使用 C++20 及以上特性；不使用编译器扩展。MSVC 和 Clang 的警告都要清零（预设开了警告即错误）。
- 动态库导出只用 `plugin_api.h` 里的 `OI_PLUGIN_EXPORT`。

## 9. 代码风格

**C++**（`.clang-format` 已配置，提交前格式化）

- 类型 `PascalCase`；函数和方法 `camelCase`；变量和参数 `snake_case`；成员变量 `snake_case_`（尾下划线）；
  常量 `kPascalCase`；宏 `OI_UPPER_CASE`；命名空间 `oi`，插件内部用匿名命名空间。
- 头文件 `#pragma once`；包含顺序：本文件对应头、标准库、第三方、本项目。
- 用 RAII 和智能指针，不手动 `new/delete`（`Image::allocate` 这类封装除外）。
- 热路径（每张图都执行的代码）不做不必要的内存分配和拷贝；图像数据通过 `shared_ptr` 共享。

**Python**

- Python ≥ 3.10，写类型注解，`ruff check` 通过，行宽 100。
- 训练依赖写成 `pyproject.toml` 的可选依赖（`detect`、`anomaly` 等），不放进基础依赖。

**TypeScript（界面）**

- 提交前用 Prettier 格式化（`npm run format`）；`tsconfig.json` 开严格模式，不用 `any` 和 `@ts-ignore`。
- 组件和类型 `PascalCase`；函数、变量和参数 `camelCase`（和 C++ 的变量写法不同，跟 TypeScript 的习惯）；
  模块级常量 `UPPER_SNAKE_CASE`。组件文件 `PascalCase.tsx`，其它文件 `camelCase.ts`。
- 接口 JSON 的字段名照接口文档原样（`snake_case`），不在界面里改名。
- React 以外的运行时依赖（路由、状态管理、组件库、图标库等）要先在 PR 里问 Max；能用浏览器自带功能的不加库。

**通用**

- 代码注释（含 Python 文档字符串）、`docs/` 下的文档、任务单、PR 描述用中文；标识符和提交信息用英文。
- 例外：文件开头的版权和 SPDX 两行、clang-format 自动加的 `// namespace oi` 这类注释保持英文原样。
- 插件给界面看的名字（`OperatorInfo`、`PortDef`、`ParamDef`、`ParamChoice` 的 `label`）用中文；`summary`、
  `description` 和错误信息用英文。
- 源文件 UTF-8、LF 换行（`.bat`/`.ps1` 除外）。
- 新功能附带测试；修复 bug 先写一个能复现的测试。

## 10. 给 AI 助手的额外规则

- 不确定的地方先问（在 PR 里评论，或在任务单里写"待确认"），不要猜着改契约或许可证。
- 不要为了通过检查而修改 `tools/check_licenses.py`、`license_policy.json` 或 CI 配置。
- 没有 Max 同意不要下载模型权重和数据集：需要时在任务单里写清楚来源和许可证，由 Max 决定。同意下载的放在仓库外面，
  只用于本地验证。任何情况都不提交。
- 引用论文或第三方项目的精度数字时注明来源链接。
