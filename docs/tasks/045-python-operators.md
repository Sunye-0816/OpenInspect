# 045 用 Python 写检测算子

- 负责人：claude（路线图第 7 项“较小的扩展”；Max 2026-12-25：“还有没做完的你跟Antigravity一起做，codex没额度了”，项目协调把这件排给 Claude，
  Max 可以改）
- 分支：按顺序几个 PR，后一个等前一个合并，都用分支 `claude/project-thread-txm7xd`
  1. 本任务单和 [契约]：注册表、服务接口、许可证登记、约定
  2. Python 这一头：`python/openinspect/`，脚本用的接口和跑脚本的程序
  3. C++ 这一头：`apps/python_host/`，起停进程、共享内存、登记成算子；`oi_cli` 能跑带 Python 算子的流程
  4. [契约] 运行环境：`cmake/OiPythonRuntime.cmake` 下载 Python、numpy、OpenCV 并装出来，CI 里用真的 Python 测
  5. 服务：接口文档 3.32 的脚本部分，Windows 上换成低权限账号
  6. 界面：“Python 算子”页
  7. 装另外的包（3.32 的 `packages`）、安装包里的“Python 算子”组件、说明书
- 依赖：任务 024（流程编辑器）、025（安装包）、041（运行中改参数）

## 目标

现有的算子都是 C++ 写好、随软件发布的，客户现场碰到特别的零件，只能等我们改软件。做完以后，用户自己用 Python 写一个检测算子，不用编译、
不用重启，存好就出现在流程编辑器的算子列表里，和别的算子一样用：

- 在界面的“Python 算子”页新建，从模板开始写，或者上传一个 `.py` 文件；有错时告诉他是第几行。
- 拖进流程，连线、填参数、试跑看结果、开始运行。参数面板按脚本里的声明自动生成，运行中也能改。
- 脚本里能用 numpy 和 OpenCV，别的包（scikit-image、PyTorch 等）自己上传来装。
- 脚本写错、崩溃、死循环，只影响它自己这一件，服务和别的工位照常。

## 脚本长什么样

一个文件一个算子，文件名就是算子名：下面这个存成 `dark_spots.py`，流程里就是 `python.dark_spots`。

```python
import cv2
import numpy as np
import openinspect as oi


class DarkSpots(oi.Operator):
    label = "数黑点"
    summary = "Counts dark blobs"
    inputs = [oi.Port("image", oi.Image, "图像")]
    outputs = [
        oi.Port("detections", list[oi.Detection], "黑点"),
        oi.Port("measurements", list[oi.Measurement], "个数"),
    ]
    params = [
        oi.Param("threshold", 80, "阈值", min=0, max=255),
        oi.Param("min_area", 20.0, "最小面积", unit="px²", min=0, max=1e6),
        oi.Param("max_count", 0, "最多允许几个", min=0, max=1000),
    ]

    def init(self):  # 可以不写。加载模型、模板放在这里，开始运行前只做一次
        self.kernel = np.ones((3, 3), np.uint8)

    def run(self, image):  # 每张图一次，参数是输入端口
        mask = cv2.inRange(image, 0, self.threshold)
        mask = cv2.morphologyEx(mask, cv2.MORPH_OPEN, self.kernel)
        contours, _ = cv2.findContours(mask, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
        spots = []
        for c in contours:
            if cv2.contourArea(c) >= self.min_area:
                spots.append(oi.Detection("黑点", box=oi.Region.from_xywh(*cv2.boundingRect(c))))
        return {
            "detections": spots,
            "measurements": [oi.Measurement("黑点个数", len(spots), upper=self.max_count)],
        }
```

- 端口的类型用 Python 的写法，和流程里的类型一一对应：

  | 流程里 | 脚本里写 | 拿到的、返回的 |
  |---|---|---|
  | `Image` | `oi.Image` | numpy 数组，形状 `高×宽` 或 `高×宽×通道`，`uint8`、`uint16` 或 `float32`，彩色按 B、G、R |
  | `std::vector<Detection>`、`<Measurement>`、`<Pose2D>`、`<Line2D>`、`<Circle2D>` | `list[oi.Detection]` 等 | 列表，里面是同名的类，字段和 `core/include/oi/types.h` 一样 |
  | `Pose2D`、`Region`、`AnomalyResult` | `oi.Pose2D` 等 | 同名的类 |
  | `bool`、`std::int64_t`、`double`、`std::string` | `bool`、`int`、`float`、`str` | 原样 |

- 参数的值写成 `self.<参数名>`。字符串参数能写可选值（界面上是下拉框），名字以 `_path` 结尾的是文件路径，规则同 C++ 算子。
  `needs_stop=True` 表示运行中不能改，加载模型用的参数要写上。
- `side_effects = True`：脚本会写 PLC、发网络消息，试跑时不运行它。
- 只有一个输出时可以直接返回它的值。`Measurement` 写了上下限就自动判合格不合格，也可以自己写 `verdict`。
- 输入的图是只读的，直接指着共享内存，不多拷贝；要改就先 `image.copy()`。脚本把图留着以后用也没问题：发现它还被拿着，下一张图换一块内存。
- 输出的图和第一张输入图一样大时，自动带上它的标定、拍照时间和相机，后面的测量照样能换算成毫米。
- `print()` 的内容进这个算子的日志，在界面上能看。出错时，试跑和运行画面显示最后一行和行号，完整的在日志里。
- 不写 `license` 就是 `LicenseRef-User-Script`（用户自己的脚本）。写了的按写的算，不许可的照样拒绝。
- 在自己的电脑上用 VS Code 写也行：把 `openinspect` 这个包下载下来，`oi.run_file(DarkSpots, "a.png", threshold=90)` 直接跑一张图。

## 做法

为什么每个算子一个进程、不嵌解释器，和实测的耗时，见 [ADR 0002](../adr/0002-python-operators-in-separate-processes.md)。

### 进程

- 流程里每个 Python 节点一个进程，加载流程时起，流程不用了就结束。脚本的内容由 C++ 那边发过去，不是进程自己去读文件，所以运行到一半
  换了脚本，进程崩了重起也还是原来那份代码。
- 标准输入输出上一行一条 JSON；脚本自己的 `print()` 和 C 库写到标准输出的东西都改道到日志，弄不乱消息。图放在共享内存里，由 C++ 那边建，
  不够大就换一块更大的。
- 用现有的 `child_process`（训练在用），从 `apps/oi_station` 挪到 `apps/python_host`，两边共用，行为不变。服务崩了，这些进程也跟着结束。
- **出错**：脚本抛异常，这一件报错，进程留着接着用。**崩溃**：这一件报错，马上重起，下一件最多等它 `timeout_ms`。**超时**：结束进程，
  同崩溃。`init()` 最多等 60 秒。
- 和 C++ 算子一样，运行中改参数时新建一个实例，也就是新起一个进程，准备好了再换上，正在检测的不等它。

### 登记

- 服务启动时起一个进程把全部脚本的声明读一遍；哪个脚本让它崩了、卡住了，就记下是哪个，换一个进程接着读剩下的。
- `Registry` 加 `replace()`、`remove()`，算子部分能在几个线程里同时用。以前造好的实例不受影响，所以正在跑的流程接着用原来的脚本。
- `oi_cli` 加 `--python-dir <脚本目录>`，不写时用流程（工位）文件旁边的 `python/`；装好的软件自己找得到运行环境，开发时用 `--python <解释器>` 指定。

### 运行环境

装软件时勾“Python 算子”就有，**默认不勾**，静默安装用 `/PYTHON=1`。里面是：

| | 版本 | 说明 |
|---|---|---|
| CPython | 3.12.16 | python-build-standalone 的包，去掉图形界面库和测试。和训练环境同一个版本，但是另一份，互不影响 |
| numpy | 2.5.5 | PyPI 官方包，和训练环境一样 |
| opencv-python-headless | 5.1.0.95 | 同上，去掉读视频用的 FFmpeg。脚本用的 OpenCV 5 和软件自己的 OpenCV 4 在不同的进程里，不冲突 |

安装包大约多 40 MB（按 Windows 的几个包压缩算的），装完占约 200 MB。

### 许可证

Python、numpy、OpenCV 本身都是宽松的许可，但它们的官方包里还编进了别的东西，2026-12-25 把三个 Windows 包拆开逐个看过。要随安装包带，白名单得
加几条，**都允许随闭源商用软件分发**：

| 加进白名单的 | 是什么 | 要注意的 |
|---|---|---|
| `GPL-3.0-or-later WITH GCC-exception-3.1` | numpy 带的 OpenBLAS 里有 GCC 编译器的一小段运行库 | GCC 用的 GPL 带例外条款，写明用它编出来的程序可以按自己的条款分发，闭源的也行（[官方说明](https://www.gnu.org/licenses/gcc-exception-faq)）。只认这一种完整写法，**GPL 照旧禁止** |
| `LicenseRef-Intel-Simplified` | OpenCV 里英特尔的加速库 IPP | 闭源但免费，允许原样转发、可以商用，要附上它的声明，不许反编译 |
| `0BSD`、`bzip2-1.0.6`、`libtiff`、`MIT-Modern-Variant` | numpy 的一部分、解压库、TIFF 读写、文字排版库 | 和 MIT、BSD 一类的宽松许可 |
| `LicenseRef-User-Script` | 用户自己写的脚本 | 不随产品发布，做法同任务 043 的厂商驱动 |

- FFmpeg（LGPL）从安装包里去掉，只有读视频文件时才用得到。
- 各自的许可证文本装进 `licenses/`。HarfBuzz 的文本 OpenCV 的包里漏了，我们补上。
- 用户另外装的包不经我们的手，许可证由他自己负责，说明书里写清楚。

另一个办法是安装包不带，照显卡加速那样由用户自己下载三个文件、在界面里传上来：白名单只用加最后一条，但是每台工控机都要多做一遍，不上网的
还要另找电脑下载。推荐随安装包带。

### 安全

存一个脚本，就是让工控机运行一段代码，而服务在 Windows 上用的是系统账号，所以：

- 默认不装这个组件；装了也只有管理员能存、删脚本和装包，工程师能看能用。都写审计日志，旧的留备份。
- Windows 上脚本的进程换成系统自带的低权限账号 LocalService（`LogonUserW`、`CreateProcessAsUserW`）：改不了程序和系统设置，读不到账号文件、证书
  私钥和对接设置。能写的只有自己的工作目录 `python/.work/<算子名>/`，脚本里用相对路径写的文件就在那里。
- 不做沙箱：它能联网，能读普通文件。来路不明的脚本不要放进来，界面上存的时候提醒。

## 要做

### 1. 任务单和 [契约]

- `core/include/oi/operator.h`、`registry.h`：`OperatorFactory` 改成 `std::function`，能带自己的数据；`Registry` 加 `replace()`、`remove()`，
  算子部分加锁。插件的写法不变，`OI_PLUGIN_ABI_VERSION` 加到 12。
- `docs/api/service-api.md`：3.32 和相关的几处（权限、审计日志、注册表、3.30、WebSocket、安全）。只加资源和字段，接口版本不变。
- `license_policy.json`、`license_policy.cpp`、`dependencies.json`：见上。pybind11 用不上了。
- `AGENTS.md`、ADR 0002。

### 2. Python 这一头（`python/openinspect/`）

- 脚本用的接口：`Operator`、`Port`、`Param`、各种结果的类；声明写错时说清楚错在哪（端口类型不认识、参数默认值超出范围、参数名和已有的成员重名）。
- 跑脚本的程序：读声明、`init`、`run`，图从共享内存来回，异常变成带行号的错误。`oi.run_file()`。
- 只用标准库和 numpy。pytest 测，CI 现有的 `python` 作业里跑。

### 3. C++ 这一头（`apps/python_host/`）和 `oi_cli`

- 进程、共享内存、消息、登记。测试用假的脚本进程和真的 Python 各测一遍：每种类型来回一致，崩溃、卡死、乱输出、图越来越大、连续换脚本，
  进程不残留、共享内存不泄漏。

### 4. [契约] 运行环境和 CI

- `cmake/OiPythonRuntime.cmake`（`OI_WITH_PYTHON=ON`）：按 SHA256 下载、去掉不带的、装进 `python/` 和 `licenses/`。`AGENTS.md` 第 8 节加一段。
- CI 的 Windows 和 Linux 打开它。测一次 Windows 上来回和启动的耗时，补进 ADR。

### 5. 服务

- 3.32 的脚本部分、3.30 的 `operator_changed`、`python_changed` 消息、审计日志、备份。
- Windows 上的低权限账号。安装包的冒烟测试里服务就是系统账号，在那里验证：脚本能跑，读不到账号文件，写不了程序目录。

### 6. 界面

- “Python 算子”页：列表（能不能用、错在哪一行、哪些工位在用）、新建（三个模板：找缺陷、量尺寸、处理图像）、上传、下载、编辑、删除、看日志。
- 编辑用浏览器自带的输入框加行号，出错时跳到那一行，不加编辑器的库。写长脚本的人用自己的编辑器写好再上传。
- 流程编辑器的算子列表多一组“自己写的（Python）”；节点的参数面板上能点过去改脚本。

### 7. 装包、安装包、说明书

- 3.32 的 `packages`：只从传上来的 `.whl` 装，不联网。每次都装到新目录里，装成了再换过去。文件名、版本要求用运行环境里 pip 带的
  `packaging` 来认，解压自己做：pip 装出来的文件在 Windows 上带着临时目录的权限，低权限账号读不到。
- NSIS 加“Python 算子”组件和 `/PYTHON=1`，冒烟测试里跑一个 Python 算子。`package.yml` 打开 `OI_WITH_PYTHON`（契约）。
- `docs/python-operators.md`：怎么写、全部接口、几个完整的例子。`install-windows.md`、`ARCHITECTURE.md`。操作手册由 Antigravity 补一节。

全部合并以后把整个功能的代码审一遍，问题改好再报完成。

## 不做

- 用 Python 写相机驱动、推理后端。
- 几个脚本共用一个模块、一个文件写几个算子：先用上再说。
- 在脚本里直接调软件的推理后端（`infer.*`）：要用训练好的模型，用现成的检测、缺陷算子，脚本接在后面。
- 断点调试：在自己的电脑上用 `oi.run_file()`。

## 验收

- [x] CI 的 Windows 和 Linux 编译、测试通过；`python3 tools/check_licenses.py` 通过
- [x] 全部合并后 macOS 通过
- [x] 上面那个 `dark_spots.py`：在界面里新建、拖进流程、试跑、连续运行，结果和直接用 Python 跑的一样
- [x] 500 万像素黑白图，除去脚本自己的时间，来回一次在 CI 的 Windows 机器上不超过 3 毫秒（中位数）：实测 0.30 毫秒，见 ADR 0002
- [x] 脚本崩溃、死循环时服务不停，别的工位不少一件，下一件恢复正常：两个工位跑 20 秒，一个反复崩溃、卡死，另一个每秒 10 件一件不少
- [x] 连续跑 10 万件，内存和句柄不涨
- [x] 不勾“Python 算子”装出来的软件和现在一样，接口报 `unavailable`
- [x] 安装包装好以后，不联网也能用；服务是系统账号时，脚本读不到账号文件
- [ ] （不挡合并）Max 在现场用真实零件写一个

### 验收依据（2026-12-30）

- #390 的自动试装测试覆盖内置运行环境、本地 wheel、低权限和保留脚本。#391 修复忙时挂起脚本的位置提示。合并后 [19ea8c8](https://github.com/Sunye-0816/OpenInspect/actions/runs/51883262100) 和 [0ed7dc7](https://github.com/Sunye-0816/OpenInspect/actions/runs/51961812321) 的 macOS 三项均通过。
- 0ed7dc7 的 [Windows 基础作业](https://github.com/Sunye-0816/OpenInspect/actions/runs/51961812271/job/160656553656) 另测 2448×2048 单通道图往返中位数 0.2197 ms。现场真实脚本和离线部署另验。

## 待确认（Max）

1. 运行环境随安装包带，白名单加“许可证”一节表里的几条。不同意的话改成用户自己下载，白名单只加 `LicenseRef-User-Script`。
   （Max 2026-12-26 批准随安装包带。）
