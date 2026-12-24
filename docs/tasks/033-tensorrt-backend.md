# 033 TensorRT 显卡推理：有 NVIDIA 显卡的工控机上用显卡跑模型

- 负责人：claude（Max 2026-12-24：“还是交给你做”）
- 分支：按顺序合并
  1. `claude/project-thread-0k2n9z`：本任务单
  2. `claude/033-contract`：[契约] 登记运行库和许可证、编译接入、CI、服务接口
  3. `claude/033-plugin`：推理后端插件 `infer.tensorrt`
  4. `claude/033-runtime`：服务安装运行库、开关、存放编译结果
  5. `claude/033-check`：服务的“显卡检查”
  6. `claude/033-ui`：界面
  7. `claude/033-docs`：安装包加组件、使用说明、现场调试步骤
- 依赖：任务 015、020（推理后端）、025（安装包）、030（上传文件、查显卡和驱动的代码）

## 目标

工控机上有 NVIDIA 显卡时，检测、分割、缺陷检测三种模型改在显卡上跑，流程不用改。装运行库、检查、打开、关掉都在 OpenInspect
界面里点。Max 手上没有带 NVIDIA 显卡的 Windows 电脑，所以**代码先写完，显卡上的验证留到现场**：现场点一次“显卡检查”，就知道能不能用、
结果和 CPU 差多少、快多少。

## 用哪一种 TensorRT（请 Max 重点看）

NVIDIA 现在有两种，接口几乎一样，运行库和许可证各是各的：

| | TensorRT for RTX 1.8.2（建议） | 完整版 TensorRT 11.5 |
|---|---|---|
| 运行库大小 | [不到 200 MB](https://docs.nvidia.com/deeplearning/tensorrt-rtx/latest/inference-library/porting.html)，下载 76 MB | [约 1 GB](https://docs.nvidia.com/deeplearning/tensorrt-rtx/latest/inference-library/porting.html) |
| 支持的显卡 | RTX 30、40、50 系列，和同一代的 RTX A、RTX Ada 等专业卡；GTX 16、RTX 20 系列要改一处（见下） | 都支持，还有服务器卡 |
| 没有显卡时能测多少 | [编译模型不需要显卡](https://docs.nvidia.com/deeplearning/tensorrt-rtx/latest/inference-library/cpu-engines.html)，云端和 CI 能一直测到“真的推理”之前 | 编译模型就要用目标显卡，大部分只能到现场第一次跑 |
| 第一次用一个模型 | NVIDIA 说[一般 15 秒以内](https://docs.nvidia.com/deeplearning/tensorrt-rtx/latest/inference-library/porting.html) | 在目标显卡上逐个试跑挑最快的，要久得多 |
| 速度 | 32 位浮点[比完整版慢一些](https://docs.nvidia.com/deeplearning/tensorrt-rtx/latest/getting-started/release-notes-1/1.5.html)，16 位接近 | 最快 |
| 从哪下载 | PyPI，国内有镜像 | NVIDIA 自己的网站 |

**建议用 TensorRT for RTX。** 现场调试时间紧，它能提前测的多得多，装起来也轻。慢的那一点对 200 ms 的节拍影响不大，但具体多快要到现场
才知道。以后要换完整版，插件的大部分代码照用，换头文件和运行库再编一个。

**GTX 16、RTX 20 系列也支持**（Max 2026-12-24：“具体显卡型号不知道，不可以兼容多型号吗？”）。这一代显卡（Turing）上它
[不支持 32 位浮点的矩阵乘法](https://docs.nvidia.com/deeplearning/tensorrt-rtx/latest/getting-started/support-matrix.html)，而我们的模型主要就是
这种运算，所以编译前把矩阵乘法的输入转成 16 位、算完再转回 32 位，其余照旧。云端试过，检测、分割、缺陷检测三种模型这样都能编译。
16 位的误差有多大，到现场用“显卡检查”和 CPU 比。更早的显卡（GTX 10 系列）和别的牌子照旧在 CPU 上跑。

没有选：

- ONNX Runtime 的 [TensorRT RTX 插件](https://github.com/NVIDIA/TensorRT-RTX-EP-ABI)：还标着 Alpha，只测到 ONNX Runtime 1.30，我们用的是 1.32。
- ONNX Runtime 自带的 CUDA 版：要另带几个大的 CUDA 库。

## 许可证（2026-12-24 重新核对）

`dependencies.json` 里 `tensorrt` 已经是 `approved`，但登记的是完整版。TensorRT for RTX 另有
[自己的许可协议](https://developer.download.nvidia.com/licenses/NVIDIA_TensorRT_RTX_License_%2821Apr2025%29.pdf)（2025-04-21 版），要另外登记，请 Max 在第 2 个 PR 里批准。
云端只能看到这份协议的摘要，登记前由 Claude 通读原文。

- **能闭源商用，不要钱。** 可以随软件分发，条件是：软件自己有实质功能；运行库只给我们的软件用；给用户的条款和 NVIDIA 的一致。
- **不能让它变成开源许可。** 我们的安装包是 Apache-2.0，放在公开网页上谁都能下，这一条容易说不清。所以**运行库不进仓库，也不进公开的安装包**，
  由用户自己从 PyPI 下载，在界面里装。以后的闭源商用版有自己的用户协议，可以直接带上。
- **没有 NVIDIA 书面同意，不能公布性能数据。** 所以测出来的速度不写进仓库、文档和 PR（仓库是公开的），只留在本机，发给 Max 看。
- NVIDIA 写明它不是给医疗、军工、航空这类关键场合设计的，用在那里出了事由使用方负责。工厂的外观检测不在此列。
- PyPI 上的安装包里附的是完整版 TensorRT 的协议，其中写明能分发的只有 `libnvinfer`、`libnvinfer_plugin`，没有提 RTX 版的文件。
  两份说法不一样，这也是不自己分发的一个原因。

## 哪些现在能测，哪些只能到现场测

| | 云端和 CI（没有显卡） | 现场 |
|---|---|---|
| 三种模型能不能编译成显卡用的格式 | 能 | |
| Windows 上加载运行库、版本不对、文件缺了、没有显卡和驱动时怎么办 | 能 | |
| 参数检查、数据转换、编译结果的存放和失效 | 能，用假的显卡接口 | |
| 界面上安装、打开、关掉、看原因 | 能 | |
| 真的推理：结果对不对，和 CPU 差多少 | | **要** |
| 速度、显存占用 | | **要** |
| Windows 服务里能不能用显卡（网上[说法不一](https://forums.developer.nvidia.com/t/cudagetdevicecount-fails-to-detect-device-in-windows-service/273671)） | | **要** |
| 长时间连续跑稳不稳、多工位一起跑 | | **要** |

想少带点未知去现场，可以在代码写完以后租一台带 RTX 显卡的 Linux 云主机跑一两个小时，提前测推理结果、速度和稳定。
[参考价](https://yangmao.ai/zh/compute/autodl/)是 RTX 3090 每小时 1.68 元、RTX 4090 每小时 3.49 元。Windows 服务那一项还是只能到现场测。
要花钱，到时候再问 Max。

## 要做

### 0. 先试能不能编译（批准后第一件事，不开 PR）

用 PyPI 上的 `tensorrt-rtx` 在云端把 RF-DETR 检测、RF-DETR-Seg 分割、Dinomaly 各编译一个，用随机权重，不下载官方权重。
**有一种编译不过就停下来**，把原因告诉 Max，再定是改导出还是换完整版，不往下写。

### 2. [契约]（`claude/033-contract`）

- `third_party/dependencies.json` 加 TensorRT for RTX，白名单两处加 `LicenseRef-NVIDIA-TensorRT-RTX`。
- `cmake/OiTensorRT.cmake`，开关 `OI_WITH_TENSORRT`，只支持 Windows x64 和 Linux x86_64。用 CUDA 12.9 的包：Windows 驱动
  [576.57](https://github.com/NVIDIA/TensorRT-RTX-EP-ABI/blob/main/docs/prerequisites.md) 就够，CUDA 13 的包要 580.88。版本和 SHA256 写死。
- 头文件在 NVIDIA 的 SDK 里，要确认许可。是 Apache-2.0 就放进 `third_party/`，不是就在编译时下载。
- CI 的 Windows 和 Linux 打开它：编译插件，从 PyPI 取运行库跑没有显卡也能跑的测试。
- `docs/api/service-api.md` 加下面的接口，只加不改，接口版本不变。`AGENTS.md` 更新推理后端和许可证两处。

| 资源 | 角色 | 说明 |
|---|---|---|
| `GET /api/v1/acceleration` | `viewer` | 显卡型号、驱动、运行库装没装、打开没有，用不了时的原因 |
| `PUT /api/v1/acceleration` | `admin` | 打开、关掉 |
| `POST`、`DELETE /api/v1/acceleration/runtime` | `admin` | 用上传好的文件装运行库；删掉 |
| `/api/v1/acceleration/check` | `engineer` | 开始检查、看进度和结果、取消 |

### 3. 插件 `infer.tensorrt`（`claude/033-plugin`）

- 优先级 300（早就约定好的）。不链接运行库，按完整路径加载；显存和拷贝用显卡驱动自带的接口，不另带 CUDA 库。
- `available()`：运行库齐、版本对、驱动能用、显卡是 GTX 16、RTX 20 系列以后的，四样都满足才是真。任何一样不满足都不影响别的后端，
  `backend: "auto"` 照旧用 OpenVINO。
- `device` 支持 `auto`、`gpu`、`gpu:<n>`；`precision` 只支持 `fp32`，其它报错。错误信息写清楚原因和怎么办。
- `load()`：编译好的结果存盘，下次直接用。换了模型内容、运行库版本、显卡或驱动就重新编译；存的文件坏了也重新编译，不报错。
  加载时先空跑一次，第一张真图不会特别慢。
- 真正调用 TensorRT 的部分单独一层，测试时换成假的，不用显卡就能测其余全部逻辑。
- 显存不够、显卡掉线时返回错误，不让服务崩溃。

### 4. 安装运行库和开关（`claude/033-runtime`）

- 装：界面给出下载链接（官方和国内镜像）和文件名，在任何一台能上网的电脑上下好，再在界面里选这个文件传上去。
  **工控机不用联网**。服务核对 SHA256，只取两个动态库和许可证，放在数据目录里只有管理员能写的地方。
- 装之前显示 NVIDIA 的许可协议，勾选同意才能装，记进审计日志。
- **装好以后默认是关的**，“显卡检查”通过才能打开，免得产线上不知不觉换了算法。停止检测时才能切换，不用重启服务。
- 模型的编译结果存在数据目录的 `cache/`，卸载软件时一起删。

### 5. 显卡检查（`claude/033-check`）

在服务自己的进程里跑，所以它通过就说明 Windows 服务能用显卡。检查时不能运行，运行时不能检查。

1. 逐项查：显卡、驱动、运行库、能不能在显卡上算一个很小的模型。哪一步不行就停在哪一步，写出原因和怎么办。
2. 选模型库里的一个模型和一批图（工位的样图或存下的图；没有就用合成图），分别用显卡和 CPU 跑，比较结果：
   - 检测、分割：分数不在阈值附近的目标一一对应，框最多差 0.5 像素，分数最多差 0.01；
   - 缺陷检测：图像分数最多差 0.001，热力图最多差 0.01。
3. 测速度：加载用了多久，每张平均多久，最慢的 5% 要多久。次数可以选 100 次，或者连续跑 30 分钟看稳不稳。
4. 结果能下载成一个文件，发给 Claude 就能看。里面没有图片，也不会自动上传。

### 6. 界面（`claude/033-ui`）

“模型”页加“显卡加速”一块：现在的状态、安装、检查、打开和关掉。运行画面写明每个工位用的是显卡还是 CPU。用显卡第一次开始运行时
提示“正在为这块显卡准备模型”。

### 7. 安装包和说明（`claude/033-docs`）

- 安装程序加组件“NVIDIA 显卡推理”，只有我们自己的插件，不含运行库。
- 现场调试步骤写成一页，见下。更新 README、ARCHITECTURE.md、`docs/install-windows.md`。Word 操作手册等软件全部做完再改。

## 现场怎么测

出发前在能上网的电脑上下好：新的安装包、76 MB 的运行库、NVIDIA 显卡驱动，拷进 U 盘。

1. 装显卡驱动，装 OpenInspect，勾上“NVIDIA 显卡推理”。
2. 登录界面，“模型”页 → “显卡加速” → 选 U 盘里的运行库文件，安装。
3. 点“显卡检查”，选现场要用的模型和十几张真实零件图。通过就点“打开”；没通过照页面上写的做，或者把结果文件发给 Claude。
4. 开始运行，看每件用时。再选“连续跑 30 分钟”测一次稳定。
5. 任何时候不对劲，点“关掉”就回到 CPU，流程不用改。

## 不做

- 16 位浮点（`fp16`）、INT8：现在的 TensorRT 要先把模型本身转成 16 位，要动导出工具。现场测完 32 位不够快再做。
- 完整版 TensorRT、Jetson、macOS、多张显卡分担一个模型、批量推理。
- 预处理搬到显卡上。
- 训练用的显卡环境（任务 030 已经做了，和这个互不影响）。

## 验收

- [ ] 第 0 步：三种模型都能编译
- [ ] CI 的 Windows 和 Linux 编译、测试通过，`python3 tools/check_licenses.py` 通过；仓库和安装包里没有 NVIDIA 的运行库
- [ ] 没有显卡、没有驱动、没装运行库、运行库文件损坏时，软件照常用 CPU，界面写得出原因
- [ ] 界面从安装运行库到检查、打开、关掉，全程不敲命令；截图放 PR 里
- [ ] 不打开显卡加速时，检测结果和速度跟现在一样
- [ ] （不挡合并）Max 在现场照“现场怎么测”走一遍，把结果文件发回来

## 待确认

- 用 TensorRT for RTX 还是完整版：选了 RTX 版。
- 现场工控机的显卡型号 Max 不知道，所以软件自己识别（见上）。
