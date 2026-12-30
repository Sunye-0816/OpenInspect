# 核心框架说明

## 组成

| 头文件 | 作用 |
|---|---|
| `oi/types.h` | `Image`、`Region`、`Pose2D`、`Line2D`、`Circle2D`、`Detection`、`Measurement`、`AnomalyResult`，以及能放进 `Context` 的 `Value` |
| `oi/context.h` | 一次检测内的共享键值表，键名 `<节点ID>.<端口名>` |
| `oi/operator.h` | `IOperator`：`info()` 声明名称、版本、许可证、端口、参数（以及给界面看的名字、单位、可选值，见下文“算子信息里给界面用的部分”）；`setHost()` 拿到宿主的注册表；`init()` 加载；`run()` 执行 |
| `oi/inference.h` | `IInferenceBackend`：推理后端插件（`infer.tensorrt`、`infer.openvino`、`infer.onnxruntime`）实现它，见下文“推理后端” |
| `oi/camera.h` | `ICameraDriver`、`ICamera`：相机驱动插件（`acquire.aravis` 等）实现它，枚举、打开相机，读写参数，取图，见下文“相机” |
| `oi/registry.h` | 算子、推理后端和相机驱动的注册表；`add()`、`addBackend()`、`addCameraDriver()` 时检查许可证，`add()` 还检查参数的可选值 |
| `oi/flow.h` | 流程：从 JSON 加载算子图，校验后按拓扑序执行，记录每个节点的耗时 |
| `oi/station.h` | 工位文件：每个工位用哪台相机、跑哪条流程、怎么存图，供连续运行读取，见下文“工位文件” |
| `oi/calibration.h` | 相机标定：读写标定文件，像素坐标和测量平面毫米坐标互相换算 |
| `oi/model_meta.h` | 读取模型元数据 `model.json`（输入尺寸、预处理方式、类别名），见下文“模型元数据 model.json” |
| `oi/net.h` | 最小的阻塞式 TCP 封装（连接、监听，收发都带超时），给需要联网的插件用 |
| `oi/platform.h` | 按完整路径加载动态库、查模块所在路径、设置环境变量（例如推理后端插件加载 ONNX Runtime） |
| `oi/plugin_api.h` | 插件导出的两个 C 符号和 ABI 版本号 |
| `oi/plugin_loader.h` | 跨平台加载 `.dll/.dylib/.so` |
| `oi/license_policy.h` | SPDX 许可证判定 |

## 插件加载流程

1. `PluginLoader::loadDirectory()` 扫描目录中名为 `oi_plugin_*` 的动态库。
2. 调用 `oi_plugin_abi_version()`，与宿主的 `OI_PLUGIN_ABI_VERSION` 不一致就拒绝。
3. 调用 `oi_register_plugin()`，插件在里面对每个算子调用 `Registry::add()`，推理后端插件调用 `Registry::addBackend()`，
   相机驱动插件调用 `Registry::addCameraDriver()`。
4. `Registry::add()`、`addBackend()`、`addCameraDriver()` 读取 `info().license`，不允许闭源商用的许可证直接拒绝
   （`kPermissionDenied`）。`Registry::add()` 还检查参数的可选值（见下一节），写法不对返回 `kInvalidArgument`。

插件必须用和宿主相同的编译器、相同版本的 OpenInspect 编译（接口是 C++ 类，不是纯 C ABI）。

算子可以在运行时增减：`Registry::replace()` 换掉或加上一个，`remove()` 去掉一个，已经造出来的实例不受影响（任务 045，界面里存了、
删了一个 Python 算子时用）。算子这一部分的函数能在几个线程里同时调用；推理后端和相机驱动只在启动时注册。

## 算子信息里给界面用的部分

界面的流程编辑器（任务 024）按注册表里的 `OperatorInfo` 生成算子列表、节点上的端口和参数面板。下面这些成员只给界面用，
都可以不写；界面上的名字用中文，`summary`、`description` 照旧用英文，放在悬停提示里（AGENTS.md 第 9 节）。

| 成员 | 说明 |
|---|---|
| `OperatorInfo::label`、`PortDef::label`、`ParamDef::label` | 界面上显示的名字，例如“卡尺测量”“图像”“搜索长度”；空时显示 `name` |
| `OperatorInfo::side_effects` | 运行时会影响外部（写 PLC、发网络消息、写文件）。界面上试跑流程时不运行这样的节点，以及要用到它们输出的节点 |
| `ParamDef::unit` | 单位，原样显示在输入框后面，例如 `px`、`mm`、`°`、`ms`；单位随别的参数变时不写 |
| `ParamDef::choices` | 字符串参数的可选值，每项是 `value`（写进流程文件）和 `label`（界面上显示），界面上是下拉框 |
| `ParamDef::advanced` | 不常改的参数，参数面板里默认收起 |
| `ParamDef::needs_stop` | 运行中不能改，要先停止运行（插件 ABI 10 加的）。改了就要重新加载模型的参数用：模型文件、推理后端、设备、精度等。`side_effects` 的算子不用写，全部参数都算 |

- `choices` 只能给字符串参数，值不能重复，默认值必须是其中之一，否则 `Registry::add()` 拒绝这个算子。
  流程加载时检查参数的值是其中之一（见下一节），插件的 `init()` 照样可以自己再查。
- 文件路径不用另外标：名字以 `_path` 结尾的字符串参数就是路径，加载时相对路径按流程文件所在目录解析（见下一节）。
- 这些成员是插件 ABI 5 加的。新成员都带默认值，只写 `ParamDef` 前五项的花括号写法照样编译，
  要写可选值时按顺序往后写，例如 `{"polarity", "...", std::string("any"), 0, 0, "极性", "", {{"any", "都可以"}, ...}}`。

## 为什么核心不依赖 OpenCV

插件可能各自依赖不同版本的 OpenCV 或推理运行时；核心只用标准库，就不会把任何第三方版本强加给插件，
也让闭源商用版的发行包更容易做许可证清单。

需要 OpenCV 的插件通过 `plugins/common/include/oi/cv_bridge.h` 在 `oi::Image` 和 `cv::Mat` 之间转换，两个方向都不拷贝像素：
`toMat()` 返回指向原图的视图，`fromMat()` 让 `oi::Image` 持有 `cv::Mat` 的引用。
按路径读写图片文件用 `oi/cv_imgio.h`：先用 `std::filesystem` 读写字节再编解码，Windows 上的中文路径也能用。
读文字、读码的算子共用 `oi/text_region.h`（找的区域、跟随位姿、转正裁剪、结果按阅读顺序排）和 `oi/op_params.h`
（读参数并检查类型和范围），两种读文字的算子还共用 `oi/charset.h`（按字拆开 UTF-8、解析 `charset` 参数）；都只有头文件，
CMake 目标 `oi::text_region`。

找线、找圆这类插件用 `oi/geom_fit.h`（CMake 目标 `oi::geom_fit`，只用标准 C++，不依赖 OpenCV，不打开
`OI_WITH_OPENCV` 也编译）稳健地拟合直线和圆：先用最小中值法求初值（组合数不超过 300 时遍历所有两点、三点组合，
超过时用固定种子的伪随机序列抽 300 组），再用内点做最小二乘（直线用正交最小二乘，圆用几何距离最小二乘），
反复重选内点直到不再变化。抽样的种子是固定的，所以同样的输入在同一平台上结果逐位相同；离群点不到一半都能找对。

需要随源码一起编译的第三方代码（例如 shape_based_matching）放在 `third_party/<名称>/`，用
`cmake/OiThirdParty.cmake` 里的 `oi_add_third_party_library` 编译成静态库再链接进插件：它关闭第三方代码的警告，
并把头文件作为系统头文件导出，这样本项目自己的代码仍然按警告即错误编译。需要 Eigen 的代码链接 `oi::eigen`。

## 流程 JSON（格式版本 1）

一条检测流程是由算子节点组成的有向无环图，存成 UTF-8 编码的 JSON 文件，由 `oi::Flow`（`oi/flow.h`）加载和执行。

```json
{
  "format": "openinspect.flow",
  "version": 1,
  "name": "亮点计数示例",
  "inputs": [{"name": "image", "type": "Image"}],
  "nodes": [
    {
      "id": "count",
      "op": "example.threshold_count",
      "params": {"threshold": 100, "max_count": 10},
      "inputs": {"image": "input.image"}
    }
  ],
  "outputs": ["count.measurements"]
}
```

顶层的键：

| 键 | 必填 | 说明 |
|---|---|---|
| `format` | 是 | 固定为 `"openinspect.flow"` |
| `version` | 是 | 格式版本，`1` 或 `2`。有工位用几台相机时要写 `2`，别的情况写哪个都一样 |
| `name` | 否 | 流程名称 |
| `description` | 否 | 给人看的说明，执行器不读 |
| `inputs` | 否 | 流程输入，每项是 `{"name": 名称, "type": 类型}`。调用方在运行前把数据放进 `Context` 的 `input.<名称>` |
| `nodes` | 是 | 节点数组，至少一个 |
| `outputs` | 否 | 流程对外给出的结果，每项写成 `<节点ID>.<端口名>`；不写表示全部节点的全部输出端口 |
| `part_id_from` | 否 | 工件编号取自哪个输出，写成 `<节点ID>.<端口名>`，类型要是 `std::string`，例如 `"read.text"`。不必写进 `outputs`。规则见接口文档 3.15 |
| `ui` | 否 | 留给图形界面保存节点位置等信息，可以是任意 JSON，执行器不读 |

节点的键：

| 键 | 必填 | 说明 |
|---|---|---|
| `id` | 是 | 节点 ID：字母、数字、下划线，不以数字开头，流程内唯一；`input` 是保留字 |
| `op` | 是 | 算子名，例如 `locate.shape_match`，必须已在注册表里 |
| `params` | 否 | 参数对象；没写的参数由算子用自己的默认值 |
| `inputs` | 视算子而定 | 算子的每个输入端口都必须连上，写成 `"端口名": "来源键"`；来源键是 `<节点ID>.<端口名>` 或 `input.<名称>` |
| `description`、`ui` | 否 | 同顶层 |

规则：

- 节点的输出端口不用写：算子 `info().outputs` 里的每个端口都写到 `<节点ID>.<端口名>`。
- 端口类型按字符串完全相等比较，写法见 `oi/operator.h` 里 `PortDef::type` 的注释（C++ 类型名去掉 `oi::`）。
- 参数按算子 `info().params` 里默认值的类型转换：整数参数只接受整数；浮点参数接受整数和小数；布尔、字符串参数只接受同类型的值。
  声明了范围（`min < max`）的数值参数超出范围就报错；声明了可选值（`choices`）的字符串参数不是其中之一就报错；
  写了算子没有声明的参数名也报错，防止拼错。
- 名字以 `_path` 结尾的字符串参数如果是相对路径，按流程文件所在的目录解析成绝对路径，这样流程文件和模板图可以放在一起整体搬动。
- 加载时检查：JSON 语法（报行号和列号）、未知的键、重复的节点 ID、算子不存在、参数不合法、端口没连或连到不存在的来源、
  两端类型不一致、有环。任何一项不通过都不会得到流程对象，错误信息写明位置。
- 加载时为每个节点创建一个算子实例，先调用 `setHost()` 把注册表交给它，再调用一次 `init()`；`init()` 失败同样报错并带节点 ID。
- 执行顺序是拓扑序，互不依赖的节点按它们在 `nodes` 里的先后执行。版本 1 只在调用线程里顺序执行，不并行。
- 运行时先检查流程输入是否齐全、类型是否正确，再逐个调用算子的 `run()`，并检查它是否按声明的类型写出了全部输出端口。
  某个节点出错就停止，返回的错误带节点 ID；`FlowRunReport` 里有每个节点的耗时。
- `Flow` 和算子实例一样不是线程安全的，多条流水线各自加载一份。每次检测用一个新的 `Context`，或者先 `clear()`。
- 只改参数时可以在原来的流程上加载（`Flow::fromJson` 的 `previous`，运行中改参数用，任务 041）：参数没变的节点直接共用原来的
  算子实例，不再 `init()`；变了的节点新建实例，通过 `HostServices::previous` 拿到原来的实例。加载时原来的流程可以正在跑；加载好以后，
  调用方在两次 `run()` 之间换成新的，原来的不再跑。加载慢的算子（深度学习）要用 `previous` 共用模型，不然改个阈值也要重新加载一遍，
  显存里还会有两份。
- 解析 JSON 用核心自带的只读解析器（`core/src/`，不在契约头文件里），核心仍然不依赖第三方库。
- 以后加新功能（条件执行、并行、子流程等）时提高 `version`；执行器拒绝不认识的版本。

## 标定文件（格式版本 1）

一台相机对一个测量平面的标定结果存成 UTF-8 编码的 JSON 文件，用 `oi/calibration.h` 读写和换算坐标，
由 `oi_cli calibrate` 生成（见下文“命令行工具 oi_cli”）。

```json
{
  "format": "openinspect.calibration",
  "version": 1,
  "model": "pinhole",
  "camera_id": "cam1",
  "image_size": {"width": 2448, "height": 2048},
  "intrinsics": {"fx": 4012.5, "fy": 4011.8, "cx": 1225.3, "cy": 1019.6},
  "distortion": [-0.081, 0.124, 0.0002, -0.0001, -0.03],
  "plane": {
    "rotation": [1, 0, 0, 0, 1, 0, 0, 0, 1],
    "translation_mm": [-48.7, -37.2, 402.9]
  },
  "rms_px": 0.09,
  "description": "棋盘格 11x8 内角点，格子 5 mm，2026-12-08 标定"
}
```

| 键 | 必填 | 说明 |
|---|---|---|
| `format` | 是 | 固定为 `"openinspect.calibration"` |
| `version` | 是 | 格式版本，目前只有 `1` |
| `model` | 是 | 相机模型，目前只有 `"pinhole"`：针孔模型加 OpenCV 的 5 参数畸变。以后支持远心镜头等再加新的名字 |
| `camera_id` | 否 | 相机 ID，与 `Image::camera_id` 对应 |
| `image_size` | 是 | 标定时的图像尺寸 `{"width", "height"}`，正整数（像素） |
| `intrinsics` | 是 | 焦距和主点 `{"fx", "fy", "cx", "cy"}`（像素），`fx`、`fy` 为正 |
| `distortion` | 是 | 5 个数：k1、k2、p1、p2、k3，顺序与 OpenCV 相同 |
| `plane` | 是 | 测量平面相对相机的位置：`rotation` 是旋转矩阵 R（按行 9 个数），`translation_mm` 是平移 t（毫米） |
| `rms_px` | 否 | 标定时的重投影误差（像素），只做记录 |
| `description` | 否 | 给人看的说明，例如标定板规格和日期 |

规则：

- 像素坐标的约定与 `Pose2D` 相同：原点在左上角像素的中心，x 向右，y 向下。
- 测量平面坐标系由标定时平放在测量平面上的标定板确定（原点和方向见下文 `oi_cli calibrate`），单位毫米，平面上 z = 0。
  平面上的点 P = (x, y, 0) 在相机坐标系中为 R·P + t，再按针孔和畸变模型投影到像素，与 OpenCV 的 `projectPoints` 相同。
- 读取时检查：未知的键报错（防止拼错）；数值都是有限数；R 正交且行列式为 1（误差不超过 1e-6）；
  主点对应的视线与测量平面的交点在相机前方。任何一项不通过都报错并写明原因。
- 需要标定的算子声明字符串参数 `calibration_path`（名字以 `_path` 结尾，相对路径按流程文件所在目录解析），
  在 `init()` 里用 `loadCalibrationFile` 读取。运行时输入图像的尺寸与 `image_size` 不同，或者图像和标定的
  `camera_id` 都不为空但不相同，算子报错，防止拿错标定。
- `Image::calibration_id` 在版本 1 里不用。
- 换算用算子 `calib.to_world`（`plugins/calib_to_world/`，不依赖 OpenCV）：输入 `image`（只用来核对尺寸和相机 ID）
  和 `poses`，输出 `poses`，给每个位姿填上 `x_mm`、`y_mm` 和 `has_physical`，其它字段原样保留。
  视线碰不到测量平面、或者畸变模型在这个像素上无解时，`has_physical` 为 false，`x_mm`、`y_mm` 为 NaN。
  `locate.shape_match` 的 `poses` 和卡尺的 `edges` 都可以直接接上，例如：

```json
{
  "id": "world",
  "op": "calib.to_world",
  "params": {"calibration_path": "cam1.calib.json"},
  "inputs": {"image": "input.image", "poses": "caliper.edges"}
}
```

- `pixelToPlane` 只换算点；`Pose2D::angle_deg` 仍是图像上的角度。以后需要测量平面上的角度时再改契约。

## 找线和找圆（measure_fit）

`plugins/measure_fit/`（依赖 OpenCV，链接 `oi::edge_core` 与 `oi::geom_fit`，许可证 `Apache-2.0 AND Zlib`）在单个插件内注册四个算子：`measure.find_line`、`measure.find_line_fixtured`、`measure.find_circle`、`measure.find_circle_fixtured`。它们在一维卡尺提取（`oi/edge_core.h`）与稳健几何拟合（`oi/geom_fit.h`）之上，输出几何元素（`std::vector<Line2D>` 或 `std::vector<Circle2D>`）、测量值（`std::vector<Measurement>`）、参与拟合的内点（`edges`）和离群点（`outliers`）。

- **卡尺布置与采样**：
  - **找线**：沿期望线段 `S → E`（长 `L_s`，方向角 `α`）均匀布置 `num_calipers` 把矩形卡尺，中心在 `S + (k + 0.5)·(L_s / N)·u`，搜索角 `θ = α − 90°`（从起点望向终点，从左手边往右手边搜；交换起点终点则反方向搜）。
  - **找圆**：在角度 `φ_k = start_angle_deg + (k + 0.5)·span_deg / N`（图像上逆时针为正）布置 `num_calipers` 把卡尺，`search_direction` 选 `outward` 或 `inward`（`init()` 要求 `search_length < 2·radius`，避免搜索线段穿过圆心）。采样采用**圆弧采样**（`cv::remap` 复用映射表），在同一半径上沿圆弧投影求平均，消除了矩形卡尺在圆弧上约 `W² / (24R)` 的半径收缩偏差。
- **稳健拟合与输出**：
  - 所有找到的候选边缘先在图像像素坐标系下按 `outlier_px` 做 LMedS + 迭代最小二乘稳健拟合（`RobustLineFitter` / `RobustCircleFitter`）。内点少于 `min_points` 或位姿越界时，`run()` 返回 `Ok`，几何输出与 `edges` 为空，`outliers` 放全部已找到的点，测量值为 `NaN` 且判定为 `FAIL`。
  - 找线的 `Line2D` 端点 `p1`、`p2` 是搜索线段起终点在拟合直线上的垂足，测量值为直线角度 `atan2(−Δy, Δx)`（`(−180, 180]` 度）；找圆的测量值为直径 `2r`（像素模式下单位 `px`）。
  - 带 `_fixtured` 的算子按 `poses[pose_index]` 做平移、旋转和缩放（中心/端点换算为 `参考点 + scale·R(θ)·v`，搜索长度、投影宽度与半径乘以 `scale`，起始角加上位姿角度）。
- **毫米模式**：配置 `calibration_path` 后，按标定核对图像尺寸和 `camera_id`；仍在像素坐标上筛选内点，再把全部内点用 `oi::pixelToPlane` 换算到测量平面后用 `oi::geom::fitLine` / `oi::geom::fitCircle` 重拟合，填写 `_mm` 字段、`has_physical = true`、平面 `rms`（毫米）和平面测量值（找线为平面角度，单位 `deg`；找圆为平面直径，单位 `mm`），同时保留像素字段供显示。若有内点无法换算到平面，测量值为 `NaN` 且判定 `FAIL`，几何结果只留像素字段（`has_physical = false`）。

## 检测结果判定（judge.detections）

把原图接到 `image`，把检测或分割结果接到 `detections`。将 `judge.measurements` 列入流程输出即可参与总判定，
也可以接给 `io.modbus_tcp`。例如，只要有一处面积至少为 12 px² 的划痕或凹坑，就判 NG：

```json
{
  "id": "judge", "op": "judge.detections",
  "inputs": {"image": "input.image", "detections": "segment.detections"},
  "params": {"classes": "划痕, 凹坑", "min_area": 12}
}
```

- `classes` 用英文逗号分隔类别名，去掉两端空白，留空选全部。按类别筛选后，剔除小于 `min_area`（默认 0）的目标。
  有掩膜按非零像素计面积，没掩膜按框算；分割出的目标没有一个像素时掩膜也是空的，同样按框算，不是 0。
  各目标独立统计，重叠部分分别计入。
- 输出依次为个数 `count`、最大单个面积 `max_area` 和总面积 `total_area`。没有目标时三项都为 0。
  个数总是判，合格范围为闭区间 `[min_count, max_count]`，默认 `[0, 0]`，上限 -1 表示不限。
  `max_area`、`max_total_area` 各自为 0（默认）时该项不判（`unknown`），否则小于或等于上限就合格。
  不限的上限记正无穷，服务 JSON 写 `null`。个数无单位。
- 默认面积和阈值都用 px²。填了 `calibration_path` 后都用 mm²，图像尺寸、相机 ID 核对同 `calib.to_world`。
  掩膜按 64 × 64 分块，在每块的原图中心位置用中心差分估算每像素对应的平面面积，再乘目标像素数并累加。
  没掩膜时将框的四个角投到平面求四边形面积。换算失败的目标保留在计数中，两项面积均为 NaN，三项全部判 FAIL。

## 读码（read.code）

`read.code`（“读码”）和 `read.code_fixtured`（“读码（跟随定位）”）用传统算法读一维码和二维码，任意角度都能读，不用模型和显卡。
在 `plugins/read_code/`，要 OpenCV，解码用 ZXing-C++（许可证 `Apache-2.0 AND BSD-3-Clause AND Zlib`）。

```json
{
  "id": "code", "op": "read.code",
  "inputs": {"image": "input.image"},
  "params": {"max_codes": 2, "effort": "thorough"}
}
```

- **码制**：QR（含 Micro QR、rMQR）、Data Matrix、Code 128（含 GS1-128）、Code 39、EAN/UPC 默认读；Code 93、ITF、Codabar、PDF417、Aztec、
  GS1 DataBar 在“更多参数”里勾上才读。只勾用得到的，读得快，也不容易误读。
- **输出**：`detections` 每个码一个：`text` 是内容，`class_name` 是码制，`box` 是旋转矩形（`angle_deg` 是读的方向），`contours` 是从码
  自己的左上角起顺时针的四个角；`confidence` 对二维码是没用掉的纠错能力（1 是一点没坏，越接近 0 越接近读不出来），一维码没有这个数，写 1。
  `count` 是个数，`text` 是全部内容，一个码一行，从上到下、从左到右。没读到不算流程出错，要不要判 NG 由 `judge.text` 定。
- **怎么找**：一种办法接一种地试，读够 `max_codes` 个或者到了 `timeout_ms`（默认 1000 ms，0 不限）就停。先在原图上读；再按条纹的方向找出斜着的
  一维码，转正了读；再对像二维码的小块试放大、模糊几档（针打、激光打的点阵码，点连起来才读得出）和锐化。`effort` 定试到哪一步：`fast` 只试前两步，
  `standard` 是默认，`thorough` 试得最多。`max_codes` 写得比图上实际的多时，每件都会把所有办法试完，耗时是读不到时的耗时。
- **少误读**：一维码要好几行读得一样，斜的还要两种办法读得一样才算；ITF 没有校验、短的容易读错，不到 6 位的不要。
- **区域**：`center_x`、`center_y`、`width`、`height`、`angle_deg`，宽或高为 0 是整张图。框小一点读得快。`read.code_fixtured` 的区域跟着
  `poses[pose_index]` 平移、旋转、缩放，没有这个位姿时什么都不读，不报错。
- **当工件编号**：一件上不止一个码（例如序列号和批次标签）时，给编号单独放一个读码节点，只勾它的码制，或者把区域框在它上面。几个码放在
  一个节点里读，漏读序列号的那一件会把批次号当成编号。
- **内容怎么写**（`text_style`）：默认照条码下面印的写，GS1 的应用标识加括号；也可以原样、把控制字符写成 `<GS>` 这样、或者写成十六进制。
- 读出率和耗时见 [任务单 036](tasks/036-read-code.md) 的“实测”。

## 内容判定（judge.text）

把读码或读文字的 `detections` 接过来，按内容判 OK/NG。只依赖核心，在 `plugins/judge_text/`。例如，要正好读到一个码，格式是 `OI-`、
两个字母、`-`、四个数字：

```json
{
  "id": "judge", "op": "judge.text",
  "inputs": {"detections": "code.detections"},
  "params": {"max_count": 1, "rule": "format", "expected": "OI-@@-####"}
}
```

| 输出的测量值 | 是什么 | 什么时候判 |
|---|---|---|
| `count` | 读到几条 | 总是判，合格范围 `[min_count, max_count]`，默认至少 1 条，`max_count` 为 -1 不限 |
| `matched` | 有几条合要求 | `rule` 不是 `none` 时。`scope` 为 `all`（默认）要每一条都合，`any` 有一条就行 |
| `days` | 读到的日期离今天几天，过去为负 | `rule` 为 `date` 并且读到了日期时，合格范围 `[min_days, max_days]` |
| `shortest`、`longest` | 最短、最长的一条有几个字 | `min_length`、`max_length` 不为 0 时 |
| `min_confidence` | 最低的置信度 | 参数 `min_confidence` 不为 0 时。二维码用它挡住快读不出来的码 |
| `repeated` | 重复了几条 | `no_duplicates` 打开时 |

- 不判的项照样输出，结论是 `unknown`，不影响总判定。一条都没读到时由 `count` 判 NG，别的项没有东西可判；
  只有 `scope` 为 `any` 的 `matched` 也算 NG，因为“至少一条符合”没做到。
- `rule`：`equals` 等于，`contains` 包含，`starts_with` 开头是，`ends_with` 结尾是，`format` 格式，`regex` 正则表达式（ECMAScript 写法）。后两种要
  整条都合。格式里 `#` 是一个数字，`@` 是一个英文字母，`?` 是任意一个字，其余照字面；要写 `#` 这几个字本身，前面加反斜杠。
- `ignore_spaces` 比之前去掉空格，`ignore_case` 不分大小写。都按字算，一个汉字算一个。
- `rule` 为 `date`（任务 037）：从内容里取出 `expected` 这种写法的日期，离今天的天数要在 `[min_days, max_days]` 里。`YYYY` 或 `YY`（算 20 开头）是年，
  `MM` 是月，`DD` 是日（可以不写），其余照字面，例如 `EXP YYYY/MM/DD`；空格都不算。`min_days` 为 -36500、`max_days` 为 36500 时那一头不限，两头都不限
  就只看是不是真有的日期。只有年月的按整个月算，有一天在范围里就合格。没找到日期时 `matched` 不算这一条，`days` 不判。“今天”按本机时间。

## 几何测量（measure_geometry）

`plugins/measure_geometry/` 只依赖核心（不依赖 OpenCV），把上游找线、找圆、定位或卡尺得到的点（`std::vector<Pose2D>`）、直线（`std::vector<Line2D>`）和圆（`std::vector<Circle2D>`）组合成几何特征或带公差判定的测量值（`std::vector<Measurement>`）。单个插件注册六个算子：

| 算子 | 输入 | 输出 | 说明 |
|---|---|---|---|
| `measure.distance_point_point` | `points_a`、`points_b` | `measurements` | 两点欧氏距离 `‖A − B‖` |
| `measure.distance_point_line` | `points`、`lines` | `measurements` | 点到无限长直线的距离，`signed` 控制是否保留正负号 |
| `measure.distance_line_line` | `lines_a`、`lines_b` | `measurements` | 两条接近平行直线的距离 `(\|s(mid_A, B)\| + \|s(mid_B, A)\|) / 2` |
| `measure.angle_line_line` | `lines_a`、`lines_b` | `measurements` | 两直线夹角（度），`range` 取 `acute`（`[0, 90]`）或 `directed`（`(−180, 180]`） |
| `measure.intersect_line_line` | `lines_a`、`lines_b` | `points` | 两条无限长直线的交点；平行（`\|sin θ\| < 1e-9`）时输出为空 |
| `measure.circle_centers` | `circles` | `points` | 把每个圆按顺序转成圆心点（`angle_deg = 0`，`scale = 1`，沿用 `score`） |

规则与约定：

- **`space` 参数**：四个输出测量值的算子都接受 `space`：`image`（默认）用像素坐标计算，距离单位为 `px`；`plane` 用测量平面的毫米坐标计算，距离单位为 `mm`。夹角单位总是 `deg`。`measure.intersect_line_line` 没有 `space` 参数，总是计算像素交点，两条线都带物理坐标（`has_physical`）且在平面内不平行时再计算毫米交点。
- **有符号距离**：直线 L 的单位方向 `u = (p2 − p1) / ‖p2 − p1‖`，右法向 `n = (−u_y, u_x)`（图像坐标系中从 `p1` 望向 `p2` 时的右手边，例如水平向右的直线，下方的点为正），点 P 到 L 的有符号距离 `s(P, L) = (P − p1)·n`。
- **夹角约定**：由 `u_A` 到 `u_B` 的有向转角 `θ = atan2(−(u_A × u_B), u_A·u_B)`，在图像上看逆时针为正（与 `Pose2D::angle_deg` 一致）；测量平面坐标系与图像同手性，`plane` 空间使用同一公式。
- **圆心距离与孔到边距离**：先用 `measure.circle_centers` 把 `std::vector<Circle2D>` 转成 `std::vector<Pose2D>`，再接入 `measure.distance_point_point` 或 `measure.distance_point_line`，不另设圆专用距离算子。
- **公差与未找到**：公差判定规则与卡尺一致（`lower == 0` 且 `upper == 0` 时为 `kUnknown`，否则 `lower ≤ 值 ≤ upper` 为 PASS，不然 FAIL）。下标越界、输入为空、退化直线或 `plane` 下缺少物理坐标时，`run()` 返回 `Ok`，测量值为 `NaN` 且判定为 `FAIL`（交点算子输出空列表）。

## 网络（oi/net.h）

需要联网的插件（第一个是任务 009 的 `io.modbus_tcp`）用核心里的 `oi/net.h`，不直接调用系统的 socket API：
Windows 的 Winsock 和 macOS、Linux 的 socket 写法不同，按 AGENTS.md 第 8 节都集中在 `core/src/net.cpp`，
核心仍然只用标准库和操作系统自带的接口。

- `TcpConnection`：`connect(host, port, timeout_ms)` 连出去，`sendAll` 发满、`receiveExact` 收满指定字节数，`close` 断开。
  连接打开 `TCP_NODELAY`，Modbus 这类一问一答的小包不会被攒着发。
- `TcpListener`：在本机地址和端口上监听（端口 0 表示由系统分配），`accept` 接受连接。测试里用它起模拟设备，
  以后做服务器模式也用它。
- 所有调用都是阻塞的，带超时（毫秒，整个调用合计）。连不上、超时、对方断开都返回 `kUnavailable`，
  消息里写明对端地址、原因和系统错误码；收发出错（包括超时）后连接自动关闭，免得下一次读到上一条消息剩下的半截。
  需要重试的插件下一次调用时重新 `connect`。
- 实例不是线程安全的，可以移动、不能复制，析构时自动关闭。
- 只做明文 TCP。不做 TLS、UDP 和异步接口，需要时再改契约。

## 输出到 PLC（io.modbus_tcp）

`io.modbus_tcp`（`plugins/io_modbus_tcp/`）是第一个输出插件：做 Modbus TCP 客户端，每次运行把输入的测量列表
按固定布局写进 PLC 的保持寄存器（总判定、项数、标志、测量值、各项判定），最后单独写序号，PLC 看到序号变了再读。
协议（FC03、FC06、FC16）在插件里自己实现，网络收发用 `oi/net.h`。寄存器布局、数值格式和 PLC 程序的读法见
[io-modbus-tcp.md](io-modbus-tcp.md)。

- `init()` 只检查参数、不连 PLC，PLC 没开时流程也能加载。`run()` 在需要时连接，连上后先读回 PLC 上的序号再接着写。
- 出错断开连接、返回 `kUnavailable`，下一次运行自动重连。连接是上一次运行留下的（PLC 可能已因空闲断开）时，
  失败后立即重连重写一次；PLC 返回异常码时不重试。
- 只接测量列表。输出位姿、合并几个节点的测量，以后加转换、合并算子再接到这里。

## 推理后端（oi/inference.h）

深度学习算子（检测、分割、缺陷）不直接调用推理运行时，而是通过推理后端插件跑模型。这样同一个算子在有 NVIDIA
显卡的机器上用 TensorRT，在别的机器上用 OpenVINO 或 ONNX Runtime，流程文件不用改。

- 后端插件命名为 `infer.<运行时>`，例如 `infer.onnxruntime`，在 `oi_register_plugin()` 里调用 `Registry::addBackend()`。
  注册时和算子一样检查许可证，另外名字必须以 `infer.` 开头，不能重名。一个插件可以同时注册算子和后端。
- 宿主（`oi::Flow`）在调用算子的 `init()` 之前调用 `IOperator::setHost()`，把注册表交给算子。需要推理的算子重写
  `setHost()` 记下注册表，在 `init()` 里调用 `Registry::createBackend()` 得到自己独占的后端实例，`load()` 模型，
  `run()` 里调用 `infer()`。注册表只保证在 `init()` 返回之前有效，之后算子只用后端实例。
- `createBackend("auto")` 按 `BackendInfo::priority` 从高到低（同优先级按名字）逐个创建，返回第一个 `available()` 的。
  约定 TensorRT 300、OpenVINO 200、ONNX Runtime 100，即“有 NVIDIA 显卡用 TensorRT，否则 OpenVINO，兜底 ONNX Runtime”。
  也可以按名字指定，算子一般把它做成字符串参数 `backend`，默认 `"auto"`。
- 张量在接口上统一用 FP32、行主序，模型的整型输入、输出由后端转换；后端内部可以用 FP16、INT8 计算。
  `inputs()`、`outputs()` 给出模型的张量名和形状，`-1` 表示动态维度。
- `ModelSpec::options` 放后端专用的选项，键名写成 `<后端短名>.<选项>`（例如 `onnxruntime.intra_op_threads`）。
  后端只看自己前缀的键，自己前缀下不认识的键报错，所以同一个流程换后端时参数不用改。
- `ModelSpec::static_shapes`（任务 037）给输入尺寸不固定的模型用，例如文字识别的图像宽度。TensorRT 只能编译固定尺寸，照这里给的形状
  编译；OpenVINO 和 ONNX Runtime 不看它，照旧按 `infer()` 时实际的形状推理。算子加载后看 `inputs()` 里还有没有 `-1`，
  没有就要按固定的尺寸准备输入。`infer.tensorrt` 每种尺寸各编译、各存一份；没给尺寸时批大小是 1，别的不固定就报错。
- 后端实例和算子实例一样不是线程安全的，每个流水线线程用自己的实例。宿主不卸载插件，后端实例可以比注册表活得久。
- 所有方法都不抛异常；`Registry` 仍然会接住工厂函数抛出的异常，转成 `kInternal`。
- **`infer.onnxruntime`**（`plugins/infer_onnxruntime/`，只在 `OI_WITH_ONNXRUNTIME=ON` 时编译，优先级 100）：兜底推理后端，只使用 CPU 执行提供器（`precision` 只支持 `"fp32"`，`device` 只支持 `"auto"` 和 `"cpu"`）。支持的元素类型为 `float`、`double`、`int8`、`uint8`、`int16`、`uint16`、`int32`、`int64`、`bool`（`float` 输入零拷贝，整型输入先四舍五入再转换，`bool` 按非零转换，输出统一转成 `float`）；支持的专用选项为 `onnxruntime.intra_op_threads`（非负整数，0 表示默认值）和 `onnxruntime.graph_optimization`（`disable`、`basic`、`extended`、`all`，默认 `all`）。插件不链接 ONNX Runtime，运行库与许可证文件放在插件旁的 `onnxruntime/` 目录，进程首次使用时先设置 `ORT_DISABLE_TELEMETRY=1` 关闭遥测，再通过 `oi/platform.h` 按完整路径加载。
- **`infer.openvino`**（`plugins/infer_openvino/`，只在 `OI_WITH_OPENVINO=ON` 时编译，优先级 200）：面向 CPU 与 x86 上 Intel 显卡的推理后端，优先级高于 `infer.onnxruntime`。
  - **设备映射**：`"auto"` 与 `"cpu"` 均映射到 `CPU`，`"gpu"` 映射到 `GPU`，`"gpu:<n>"` 映射到 `GPU.<n>`；合法设备不在本机可用列表时返回 `kUnavailable`，其它值（如 `"cuda:0"`、`"npu"`）返回 `kInvalidArgument`。`"auto"` 不使用 OpenVINO 的 `AUTO` 设备：工业检测要求同一批次图片前后精度一致，不能在推理中途先跑 CPU、显卡编译完成后再切到 GPU。
  - **精度与编译属性**：`"fp32"` 编译时显式设置 `INFERENCE_PRECISION_HINT=f32`（避免在支持 BF16 等低精度的硬件上默认降精度导致输出偏差）；`"fp16"` 先查询设备的 `OPTIMIZATION_CAPABILITIES`，仅在列出 `FP16` 时设为 `f16`，否则返回 `kInvalidArgument`；`"int8"` 及其他值返回 `kInvalidArgument`。编译时固定设置 `PERFORMANCE_HINT=LATENCY`。
  - **专用选项**：`openvino.num_threads`（非负整数，对应 `INFERENCE_NUM_THREADS`，0 表示使用 OpenVINO 默认值）和 `openvino.cache_dir`（模型编译缓存目录，对应 `CACHE_DIR`，空字符串表示不缓存，适合 GPU 加速重复启动）。
  - **元素类型与加载方式**：支持的元素类型与 `infer.onnxruntime` 相同（`float`、`double`、`int8`、`uint8`、`int16`、`uint16`、`int32`、`int64`、`bool`，`float` 输入零拷贝，输出统一转成 `float`）。插件不链接 OpenVINO，仅通过 C 接口（`openvino/c/openvino.h`）按完整路径加载插件旁 `openvino/` 目录里的 C 运行库；每个进程只加载一次、创建一个共享 `ov_core_t`（进程退出时不释放也不调用 `ov_shutdown`）。
- **`infer.tensorrt`**（`plugins/infer_tensorrt/`，任务 033，优先级 300）：NVIDIA 显卡（GTX 16、RTX 20 系列以后）上的推理后端，用 TensorRT for
  RTX。不碰 TensorRT 的部分总是编译，用假的显卡接口和假的驱动测试；真正调用 TensorRT 的部分（`trt_runtime.cpp`，
  `gpu_runtime.h` 的实现）和插件只在 `OI_WITH_TENSORRT=ON` 时编译，头文件来自 NVIDIA 的开发包（见 AGENTS.md 第 8 节），测试用真的
  运行库加假的驱动。**还没在真的显卡上跑过**，留到现场用界面里的显卡检查来验证（`docs/gpu-acceleration.md`）。
  - **和显卡驱动打交道**（`cuda_driver.h`）：显存、传数据、同步只用显卡驱动自带的 CUDA 接口，按名字从系统的驱动库里取函数，声明是自己写的，
    编译不用装 CUDA，也不带 CUDA 的运行库。没装驱动时加载失败，后端就是不可用，不影响别的。
  - **运行库不随软件分发**，由用户在界面里装到数据目录。所以插件除了 `plugin_api.h` 规定的两个函数，还导出
    `oi_infer_tensorrt_configure`、`oi_infer_tensorrt_probe`（`oi/tensorrt_control.h`）：程序用它们告诉插件运行库在哪、开没开，
    问现在能不能用。`available()` 在开着、运行库能加载、有能用的显卡时才为真，不满足时 `"auto"` 照旧用 OpenVINO。
  - **参数**：`device` 支持 `"auto"`、`"gpu"`、`"gpu:<n>"`，`"cuda"` 等同 `"gpu"`；`precision` 只支持 `"fp32"`，并且关掉了 TensorRT 默认的
    TF32（乘法前把数舍入到 10 位尾数，快一些，但是结果和 CPU 差得更多）；专用选项只有
    `tensorrt.cache_dir`（编译好的模型存在哪，不写时用程序给的目录）。
  - **GTX 16、RTX 20 系列另外编译**：TensorRT for RTX 在它们上不支持 32 位浮点的矩阵乘法，编译前把矩阵乘法的输入转成 16 位、
    算完再转回来，结果和 CPU 差得多一些，要不要用看显卡检查。RTX 30 系列以后的显卡还是全部按 32 位算。
  - **选得太多的 TopK**：TensorRT 一次最多选 3840 个。Dinomaly 给整张热力图排序，再切出最大的一小段，编译前改成只选 3840 个，结果一样。
  - **编译结果存两份**（`engine_cache.h`）：引擎由模型内容和运行库版本决定，RTX 30 系列以后的显卡通用；第一次推理时为这块显卡临时编译的
    程序还跟显卡和驱动有关。文件带校验值，坏了、对不上就重新编译，不报错；总共超过 4 GB 时从最久没用的删起。
  - **加载时先空跑一次**，第一张真图不会特别慢。几个工位用同一个模型时排队编译，后面的直接读前面存下的。
  - 显存不够时错误消息以 `out of GPU memory` 开头，服务靠它认出来。
- **Mac M2 CPU 双后端实测对比**（Release 构建，ONNX Runtime 1.32.0 vs OpenVINO 2026.5.0，`device="auto"`、`precision="fp32"`，`oi_cli bench --warmup 5 --repeat 100`，仅代表 Mac M2 ARM CPU；x86 CPU 与 Intel 核显速度待 Windows 工控机实测）：

  | 模型（输入尺寸） | `infer.onnxruntime` 均值 / p95 | `infer.openvino` 均值 / p95 | 同一批图输出最大偏差（OpenVINO vs ORT） |
  |---|---:|---:|---|
  | `dinomaly-small`（`392 × 392`） | `232.4 ms` / `237.3 ms` | `5856.0 ms` / `5932.3 ms` | 18 张验证图：分数 `3.58e-7`、热力图 `3.03e-6` |
  | `rf-detr-nano`（`384 × 384`） | `110.7 ms` / `113.0 ms` | `119.9 ms` / `124.7 ms` | 10 张图 93 框一一对应：坐标 `0.0066 px`、分数 `1.52e-4` |
  | `rf-detr-medium`（`576 × 576`） | `274.4 ms` / `278.9 ms` | `267.8 ms` / `274.2 ms` | 10 张图 105 框一一对应：坐标 `0.1057 px`、分数 `3.27e-3`（其余 104 框 `≤ 1.77e-4`） |

  - 注：`dinomaly-small` 在 OpenVINO ARM CPU 上偏慢来自模型内部计算图像分数的单个 `TopK` 节点（`node_sort__1`，对 `392 × 392` 全图排序）落到 `ref_f32` 参考实现（占总耗时约 96%，其余 605 个节点合计约 `265 ms`）；在 ARM CPU 上运行 Dinomaly 时可通过 `backend: "infer.onnxruntime"` 规避。

## 模型元数据 model.json（格式版本 2）

`python/oi_tools` 导出的每个模型是一个目录，里面是 `model.onnx` 和 `model.json`。用模型的算子默认在 `.onnx`
同一目录找 `model.json`，用核心的 `oi::loadModelMetaFile()`（`oi/model_meta.h`）读取；Python 端是
`oi_tools.model_meta.ModelMeta`。两边的检查规则相同，`tests/data/model_meta/` 里的样例两边的测试都读。

```json
{
  "name": "rf-detr-medium-coco",
  "task": "detect",
  "architecture": "rf-detr-medium",
  "license": "Apache-2.0",
  "input_width": 576,
  "input_height": 576,
  "input_channels": 3,
  "source": "权重的下载地址、预训练和训练数据",
  "color": "rgb",
  "resize": "stretch",
  "mean": [0.485, 0.456, 0.406],
  "std": [0.229, 0.224, 0.225],
  "classes": ["", "person", "bicycle", "..."],
  "max_detections": 300,
  "onnx_opset": 17,
  "schema_version": 2
}
```

| 键 | 必填 | 含义 |
|---|---|---|
| `schema_version` | 是 | 格式版本，必须是 2；读取时先看它，版本不对直接报错 |
| `name`、`architecture` | 是 | 模型名、模型结构（例如 `rf-detr-medium`），都不能为空；算子用 `architecture` 确认输出格式 |
| `task` | 是 | `detect`、`segment`、`anomaly`、`classify`、`text_detect`（找文字行）或 `text_recognize`（读一行文字） |
| `license` | 是 | 权重的 SPDX 许可证表达式；随产品发布的模型只能用 `dependencies.json` 里已批准的权重 |
| `source` | 否 | 权重来源，默认空 |
| `input_width`、`input_height` | 是 | 模型输入尺寸，1~16384 的整数；`text_detect` 是长、宽的上限，`text_recognize` 的宽是上限 |
| `input_channels`、`color` | 否 | 默认 3 和 `"rgb"`；`"bgr"` 也是 3 通道，`"gray"` 必须配 1 通道 |
| `resize` | 文字任务必填 | 由 `task` 决定：`text_detect` 是 `"keep_ratio"`，`text_recognize` 是 `"fit_height"`，其余是 `"stretch"`（默认） |
| `mean`、`std` | 否 | 每个通道一个数，默认 ImageNet 的值；`std` 必须为正 |
| `classes` | 除 `anomaly` 外必填 | 按类别槽位排列的类别名，至少有一个不为空；`text_recognize` 是字表，见下 |
| `max_detections` | 否 | 检测、分割最多取多少个结果再按阈值过滤，默认 0（不限制） |
| `onnx_opset` | 否 | 默认 17，不能小于 17；两种文字任务直接用发布方给的 ONNX，不能小于 11 |
| `evaluation_only` | 否 | `true` 表示只能用来开发测试，不能交付（例如官方预训练权重转出的模型），默认 `false`；算子不看它，由界面标出来。只在为 `true` 时写进文件，加这个键以前的版本照样能读别的模型 |

不认识的键直接报错，防止拼错的键被悄悄忽略。

**预处理约定**（C++ 算子必须和训练时一致；共用实现在 `oi/model_input.h`，CMake 目标 `oi::model_input`）：

1. 像素值换算到 0~1：U8 除以 255；U16 先整除 257 变成 8 位再除以 255（与 rfdetr 读 16 位灰度图的做法相同）；
   F32 视为已经在 0~1 之间。
2. 通道：`oi::Image` 的 3 通道是 B、G、R（见 `oi/types.h`）。`color` 是 `"rgb"` 时换成 R、G、B，`"bgr"` 时不换；
   1 通道图给 3 通道模型时复制成 3 个通道；3 通道图给 `"gray"` 模型时按 OpenCV 的 `COLOR_BGR2GRAY` 转灰度；
   4 通道图去掉第 4 个通道。
3. 缩放（`"stretch"`）：不保持长宽比，直接缩放到 `input_width × input_height`。双线性、像素中心对齐、不做抗锯齿，
   即 OpenCV 的 `INTER_LINEAR`，与 rfdetr 推理时的 `antialias=False` 一致。先转成浮点再缩放，结果更接近 PyTorch。
   文字任务的两种缩放也用 `INTER_LINEAR`，但是和官方一样，先变成 8 位的 B、G、R 再缩放：
   - `"keep_ratio"`：保持长宽比，长边由算子定，不超过 `input_width`、`input_height`，两边再各取最近的 32 的倍数。
   - `"fit_height"`：高缩放到 `input_height`，宽按同一比例、不超过 `input_width`，右边不够的在归一化之后补 0。
4. 按模型的通道顺序算 `(x - mean[c]) / std[c]`，排成 NCHW 的 float32。

**类别槽位**：`classes[i]` 是模型第 `i` 个类别输出的名字。空字符串表示这个槽位不用，落在上面的结果不报告。
rfdetr 的 COCO 预训练模型有 91 个槽位，槽位号就是 COCO 的类别 ID（1~90，中间有空号，槽位 0 不用）；
用从 0 开始的连续类别 ID 训练的模型，最后一个槽位是没训练过的“无目标”槽位，也写成空字符串。
`text_recognize` 的 `classes` 是字表：每个槽位一个字，槽位 0 是空字符串（CTC 的空白），一个字连着出现、中间没有空白时只算一个。

**`max_detections`**：DETR 类检测模型（RF-DETR）的后处理先把所有（查询，类别）组合按得分从高到低排序
（得分相同按展平后的下标从小到大），取前 `max_detections` 个，再按阈值过滤。一个查询可以在多个类别上都留下结果。

## 目标检测（detect.rf_detr）

`detect.rf_detr`（`plugins/detect_rf_detr/`，界面名“目标检测”，依赖 OpenCV `oi::cv_bridge` 与 `opencv_imgproc`，许可证 `Apache-2.0 AND Zlib`）是阶段二的目标检测算子，同时支持 **RF-DETR**（`rf-detr-*`，不含分割的 `rf-detr-seg-*`）与 **D-FINE**（`d-fine-*`）两种模型：编译时不依赖 ONNX Runtime，运行前由宿主（`oi::Flow`）通过 `setHost()` 传入注册表，在 `init()` 中调用 `Registry::createBackend` 创建推理后端并加载模型。

- **模型目录**：包含导出的 `model.onnx` 与同目录的 `model.json`（格式版本 2）。`init()` 读取 `model.json` 并校验 `task == "detect"`、`architecture` 以 `"rf-detr-"`（不含 `"rf-detr-seg-"`）或 `"d-fine-"` 开头且后缀非空、`resize == "stretch"`，且用 `oi::evaluateLicense` 检查 `model.json` 声明的权重许可证（不合规时返回 `kPermissionDenied`）。
- **参数**：
  - `model_path`（必填字符串）：`model.onnx` 路径（以 `_path` 结尾，在流程文件中按流程文件所在目录解析相对路径）；
  - `backend`（字符串，默认 `"auto"`）：传给 `Registry::createBackend` 的后端名；
  - `device`（字符串，默认 `"auto"`）：原样填入 `ModelSpec::device`（如 `"auto"`、`"cpu"`、`"gpu"`、`"gpu:0"`）；后端不支持时 `init()` 返回后端错误；
  - `precision`（字符串，默认 `"fp32"`）：原样填入 `ModelSpec::precision`（如 `"fp32"`、`"fp16"`）；换成 `gpu` 或 `fp16` 之前，务必先用金样本对比输出偏差；
  - `score_threshold`（浮点，默认 `0.5`，范围 `[0, 1]`）：只保留 sigmoid 得分**严格大于**该阈值的检测；
  - `max_detections`（整数，默认 `0`）：先取前 K 个（查询，类别）组合再按阈值过滤；`0` 表示沿用 `model.json` 的值（两者均为 `0` 时不限制）。
- **输入与输出**：输入 `image`（`Image`，支持 U8 / U16 / F32，1 / 3 / 4 通道）；输出 `detections`（`std::vector<Detection>`，按得分降序、同分按展平下标 `q * C + c` 升序排列，已丢弃空类别槽位）和 `count`（`std::int64_t`）。输入张量、输出张量与缩放中间图像均在 `init()` 中预分配并在 `run()` 中复用。
- **框的坐标约定**：模型输出归一化的 `(cx, cy, w, h)` 先换算为原图像素坐标 `(x1, y1, x2, y2)` 并裁剪到 `[0, width] × [0, height]`（与 `rfdetr` 输出一致），再按 OpenInspect 左上角像素中心为原点的坐标系转为 `Region::Kind::kRect`：`cx = (x1 + x2) / 2 - 0.5`、`cy = (y1 + y2) / 2 - 0.5`、`width = x2 - x1`、`height = y2 - y1`。
- **导出模型**：一般在界面的“模型”页里下载权重、转换。用命令行时，在开发机上安装 `python[detect]` 后，使用 `python3 -m oi_tools.export_rfdetr --variant <nano|small|medium|large> --out <输出目录>`（自训练检查点另传 `--checkpoint <路径> --license <SPDX>`）生成 `model.onnx` 和 `model.json`。
- **用自己的图片训练（RF-DETR）**：一般在界面的“模型”页里训练，用的也是下面的工具：`python3 -m oi_tools.train_rfdetr --data <标注目录> --variant <尺寸> --out <输出目录>`（安装 `python[detect-train]`，检测和分割通用）。读 COCO JSON 或 YOLO txt，从 DINOv2 ViT-S/14 骨干（Apache-2.0）加随机的检测头开始训练，直接写出 `model.onnx`、`model.json` 和 `train_report.json`（按上面的预处理和后处理规则算的漏检、误报、AP50 和建议阈值）。训练时图片的缩放也按“预处理约定”，不带抗锯齿。步骤见 `docs/train-models.md`。
- **D-FINE（`d-fine-nano`、`d-fine-small`）**：面向没有独立显卡的工控机，固定 `640 × 640` 输入、0~1 RGB（`mean` 全 0、`std` 全 1）、输出 `dets [1, 300, 4]` 与 `labels [1, 300, 类别数]`（无空类别槽位），直接复用 `detect.rf_detr` 的预处理与解码，算子名不变、旧流程照常可用。
  - **训练与导出**：`python3 -m oi_tools.train_dfine --data <标注目录> --variant d-fine-nano|d-fine-small --coco-weights <权重文件> --out <输出目录>`（与 `train_rfdetr` 共用 `oi_tools/detection_training.py` 的数据划分、增强配置、ONNX 评估与报告）。模型基于 `transformers` 的 `DFineForObjectDetection`，结构参数写死并设 `HF_HUB_OFFLINE=1` 不联网；初始权重仅接受经 SHA256 核对的 Apache-2.0 COCO 从头训练权重（`ustc-community/dfine-{nano,small}-coco`，拒绝 Objects365 权重），不自动下载。训练用 AdamW（骨干 `lr`、其余 `2×lr`、梯度裁剪 `0.1`、第 1 轮预热后余弦降到 5%）和指数滑动平均（`0.98 × (1 − e^(−步数/20))`，含 BatchNorm 统计量），图像先按 `load_and_preprocess_image` 拉伸为 `640 × 640` uint8 存在工作目录按批读，检查点去掉与 `model.decoder.*` 重复的 `class_embed.`/`bbox_embed.` 键以支持类别数变化后续训，按 opset 17（`dynamo=False`）导出静态形状单文件 `model.onnx`。
  - **Mac M2 CPU 实测耗时**（Release 构建，输入 `640 × 640`，随机参数，`oi_cli bench --warmup 5 --repeat 50`，`device="cpu"`、`precision="fp32"`）：`d-fine-nano` 为 `infer.onnxruntime` 均值 `38.2 ms`（p95 `38.7 ms`）、`infer.openvino` 均值 `43.1 ms`（p95 `45.0 ms`）；`d-fine-small` 为 `infer.onnxruntime` 均值 `109.6 ms`（p95 `116.7 ms`）、`infer.openvino` 均值 `118.1 ms`（p95 `131.0 ms`）。
- **权重许可证状态**：仅支持 Apache-2.0 许可的 `nano`、`small`、`medium`、`large` 四个尺寸（`atto`/`femto`/`pico`/`xlarge`/`2xlarge` 为 PML 付费许可，已排除）。官方预训练 COCO 权重在 `third_party/dependencies.json` 中状态为 `pending`（因论文含 Objects365 预训练），仅用于本地开发、测试与对比，不随产品发布，也不用于初始化随产品发布的模型。

## 实例分割（segment.rf_detr）

`segment.rf_detr` 与 `detect.rf_detr` 同在 `plugins/detect_rf_detr/` 插件内注册（依赖 `oi::model_input` 与 `opencv_imgproc`，许可证 `Apache-2.0 AND Zlib`），共用 `rf_detr_common.h/.cpp` 完成参数解析、元数据与许可证检查、推理后端加载、张量核对、选查询与框换算。

- **模型目录**：包含导出的 `model.onnx` 与同目录的 `model.json`（格式版本 2）。`init()` 校验 `task == "segment"`、`architecture` 以 `"rf-detr-seg-"` 开头、`resize == "stretch"`，经 `oi::evaluateLicense` 检查权重许可证，并核对后端输出恰好为 `dets` `[1, Q, 4]`、`labels` `[1, Q, C]`、`masks` `[1, Q, Mh, Mw]`（`Mh`、`Mw` 为正数，`Q` 与 `dets` 一致）。把检测模型误传给 `segment.rf_detr` 时提示改用 `detect.rf_detr`，反之亦然。
- **参数**：与 `detect.rf_detr` 共用 `model_path`、`backend`、`device`、`precision`、`score_threshold`、`max_detections` 6 个参数，另增一个高级参数：
  - `contour_tolerance_px`（浮点，默认 `2.0`，范围 `[0, 50]`，单位 `px`，`advanced`）：`cv::approxPolyDP` 轮廓简化容差；`0` 表示不简化（除非单条轮廓超过 512 个点）；只影响轮廓点数，不影响掩膜像素。
- **输入与输出**：输入 `image`（`Image`，支持 U8 / U16 / F32，1 / 3 / 4 通道）；输出 `detections`（`std::vector<Detection>`）和 `count`（`std::int64_t`）。同一查询留下多个类别时，掩膜与轮廓只计算一次。每次 `run()` 均新分配裁剪掩膜缓冲区，不修改下游持有的上一帧输出；中间工作区跨帧复用。
- **坐标约定与掩膜/轮廓生成**：
  - **框**：与 `detect.rf_detr` 相同（`Region::Kind::kRect`，OpenInspect 左上角像素中心为原点）。
  - **掩膜**：不在整张原图上放大，而是先找出大于 0 的掩膜格子的外接范围、四周各扩 1 格并换算到原图裁剪；在该局部区域内按 `INTER_LINEAR`（`align_corners=False`，原图像素 `x` 对应格子坐标 `(x + 0.5) × Mw / W - 0.5`，越界取边缘格子）自行执行先横后竖两遍一维插值，大于 0 为 255、否则为 0，不按框裁剪，再收紧到目标像素的外接矩形写入 `mask`（U8 单通道 0/255）及 `mask_x`、`mask_y`（`mask(u, v)` 对应原图像素 `(mask_x + u, mask_y + v)`）。若无任何目标像素，`mask` 与 `contours` 留空，结果照常输出。
  - **轮廓**：在 `mask` 上用 `cv::findContours(RETR_CCOMP, CHAIN_APPROX_NONE)` 提取外轮廓和孔，加上 `(mask_x, mask_y)` 得到原图像素中心坐标（与 `Pose2D` 相同，填充采用奇偶规则），再按 `contour_tolerance_px` 简化。简化后不足 3 个点时改用未简化轮廓，原始也不足 3 个点则丢弃（掩膜中仍保留）；超过 512 个点时从 `max(2 × tol, 1)` 起加倍容差重简，保证每条轮廓点数在 `[3, 512]` 内。
- **掩膜粗细**：RF-DETR-Seg 输出掩膜分辨率为 `M = R / 4`（例如 `seg-nano` 为 `78 × 78`、`seg-medium` 为 `108 × 108`）。在 500 万像素图像（`2448 × 2048`）上使用 `seg-medium` 时，单个掩膜格子约合 `23 × 19` 个原图像素；轮廓适合看目标位置、大致形状和估算面积，不能替代卡尺或找线找圆做精密尺寸测量，小于一个格子的微小缺陷也难以分出。
- **导出模型与权重状态**：支持全部 6 个 Apache-2.0 分割尺寸（`seg-nano`、`seg-small`、`seg-medium`、`seg-large`、`seg-xlarge`、`seg-2xlarge`；注意 `seg-xlarge`/`seg-2xlarge` 在 `rfdetr` 主包里为 Apache-2.0，与检测的 PML `xlarge`/`2xlarge` 不同）。导出命令：`python3 -m oi_tools.export_rfdetr --variant <seg-nano|...|seg-2xlarge> --out <输出目录>`（Windows 详细步骤见 `docs/prepare-models.md`）。官方 COCO 预训练分割权重（论文含 Objects365 + SAM 2 预训练）在 `third_party/dependencies.json` 中状态为 `pending`，仅用于开发、测试和速度评估，不得随产品发布。
- **实测耗时（Mac Apple M2 CPU，Release 构建）**：
  - 推理全流程（`oi_cli bench --warmup 5 --repeat 50`，`device="auto"`、`precision="fp32"`，随机初始化权重，仅代表 Mac M2 CPU；x86 工控机与 Intel 显卡以现场 `oi_cli bench` 为准）：

    | 模型（输入 / 掩膜） | `infer.onnxruntime` 均值 / p95 | `infer.openvino` 均值 / p95 |
    |---|---:|---:|
    | `rf-detr-seg-nano`（`312 × 312` / `78 × 78`） | `170.4 ms` / `175.1 ms` | `187.3 ms` / `196.8 ms` |
    | `rf-detr-seg-small`（`384 × 384` / `96 × 96`） | `236.5 ms` / `251.0 ms` | `250.1 ms` / `255.1 ms` |
    | `rf-detr-seg-medium`（`432 × 432` / `108 × 108`） | `329.6 ms` / `337.6 ms` | `341.2 ms` / `353.6 ms` |

  - 后处理实测（`2448 × 2048` 图像、10 个约 `414 × 413` 像素的目标、`contour_tolerance_px = 2.0`，零耗时假后端对比 `detect.rf_detr` 与 `segment.rf_detr`，50 次均值）：纯掩膜局部上采样与轮廓提取约 **`1.52 ms`**（含 500 万像素预处理合计 `6.20 ms` / p95 `6.70 ms`）。
- **“分割 + 判定”示例流程**（搭配 `judge.detections` 将分割结果转为可进总判定和 PLC 的 `Measurement`）：

  ```json
  {
    "format": "openinspect.flow",
    "version": 1,
    "name": "缺陷分割与判定示例",
    "inputs": [
      {"name": "image", "type": "Image"}
    ],
    "nodes": [
      {
        "id": "seg",
        "op": "segment.rf_detr",
        "params": {
          "model_path": "../models/rf-detr-seg-nano-coco/model.onnx",
          "backend": "auto",
          "device": "auto",
          "precision": "fp32",
          "score_threshold": 0.5,
          "contour_tolerance_px": 2.0
        },
        "inputs": {"image": "input.image"}
      },
      {
        "id": "judge",
        "op": "judge.detections",
        "params": {
          "classes": "",
          "min_area": 50.0,
          "min_count": 0,
          "max_count": 0,
          "max_area": 5000.0,
          "max_total_area": 10000.0
        },
        "inputs": {
          "image": "input.image",
          "detections": "seg.detections"
        }
      }
    ],
    "outputs": ["seg.detections", "seg.count", "judge.measurements"]
  }
  ```

## 缺陷检测（anomaly.dinomaly）

`anomaly.dinomaly`（`plugins/anomaly_dinomaly/`，界面名“缺陷检测”，依赖 `oi::model_input`、`oi::cv_bridge` 与 `opencv_imgproc`，许可证 `Apache-2.0 AND Zlib`）是阶段二的无监督/单类缺陷检测算子：只用良品图即可生成模型，适合缺陷样本稀缺的产线，同时支持 **Dinomaly**（`dinomaly-*`）与**良品比对 PatchCore**（`patchcore-*`）两种模型。编译时不依赖 ONNX Runtime，运行前由宿主（`oi::Flow`）通过 `setHost()` 传入注册表，在 `init()` 中调用 `Registry::createBackend` 创建推理后端并加载模型。

- **训练与导出**：一般在界面的“模型”页里训练（见 [train-models.md](train-models.md)）。用命令行时，在训练机（需 Python 3.11+，安装 `python[anomaly]`）上运行：

  ```sh
  python3 -m oi_tools.train_dinomaly --good <良品目录> --out <输出目录> \
      [--defect <缺陷目录>] [--encoder small|base|large] [--size 392] [--max-steps 5000]
  ```

  - 编码器为带寄存器的 DINOv2（`timm/vit_{small,base,large}_patch14_reg4_dinov2.lvd142m`，Apache-2.0），首次训练由 `timm` 自动下载到缓存；导出的模型包含 DINOv2 权重，许可证为 `Apache-2.0`。
  - 工具已将 Dinomaly 默认的 `Resize(448) + CenterCrop(392)` 改为“直接拉伸到 `S × S`、不裁剪、不抗锯齿”，覆盖图像边缘并与 C++ `oi::model_input` 预处理保持一致。
  - 优先按 opset 17 导出单文件 `model.onnx`（不含外部权重文件），若不支持自动回退到 opset 18 并写入 `model.json`；同时在 `--out` 目录生成 `train_report.json`（含验证集分数、AUROC/F1 与建议阈值 `suggested_threshold`）。
- **良品比对（PatchCore，`patchcore-small`）**：适合良品只有十几张、现场换型要求几分钟出模型的场景。用命令行时运行：

  ```sh
  python3 -m oi_tools.train_patchcore --good <良品目录> --out <输出目录> \
      [--defect <缺陷目录>] [--size 392] [--batch-size 8] [--seed 0] [--device auto] [--encoder-weights <文件>]
  ```

  - **做法**：复用与 Dinomaly small 相同的 DINOv2 带寄存器编码器（`timm/vit_small_patch14_reg4_dinov2.lvd142m`，Apache-2.0），不训练权重，提取每张良品各 14×14 小块的 384 维单位长度特征建特征库；总数超过 `10000` 时用 anomalib 的 `KCenterGreedy` 采样保留 `10000` 个。检测时对每块求与库里最像特征的余弦距离 `1 − cos`，整图原始分取距离最大的 **3 块**的平均，热力图由各块距离双线性放大到 `S × S` 得到。编码器、特征库、打分和归一化合并导出为单文件 `model.onnx`（固定批大小 1，不含 `NonZero`/`Loop`/`If`，导出后用 ONNX Runtime 与 PyTorch 逐样校验误差不超过 `1e-3`）。
  - **阈值与归一化**：不切分验证集；给第 `i` 张良品打分时只和库里其余良品的特征比（留一法），图像阈值取 `θ = 1.2 × 良品留一法最高原始分`、像素阈值取 `1.2 × 良品单块最大距离`；良品几乎是同一张图（最高原始分不到 `0.001`）时报错，要求换不同工件的图。归一化直接用 `min = 0`、`max = 2θ`（即 `raw / (2θ)` 裁到 `[0, 1]`，`0.5` 即阈值，不用 anomalib 的 `PostProcessor`）；有缺陷图时用于计算 `metrics` 与 `suggested_threshold`；算建议阈值前先把缺陷的原始分截到 `2θ`，建议阈值因此总小于 `1`（算子只在分数大于阈值时判不合格）。
  - **适用边界（短处）**：良品比对只判断“这一块像不像良品上的某一块”，不管空间位置，因此**少一个孔、漏装一个件**（缺失位置呈平坦底面，良品上各处都有类似平块）**查不出来**。这类缺件/少孔检查应改用目标检测数个数（`detect.rf_detr` 加 `judge.detections`）。
- **`model.json` 约定**：与 `model.onnx` 同目录，格式版本 2。`task` 为 `"anomaly"`、`architecture` 为 `"dinomaly-small"` / `"dinomaly-base"` / `"dinomaly-large"` 或 `"patchcore-small"`、`color` 为 `"rgb"`、`resize` 为 `"stretch"`、`classes` 为 `[]`、`max_detections` 为 `0`；**`mean` 为 `[0.0, 0.0, 0.0]`、`std` 为 `[1.0, 1.0, 1.0]`**（ImageNet 归一化已包含在导出的 ONNX 图内，C++ 只做 0~1 换算与拉伸，不再归一化）。`init()` 校验上述字段及 `oi::evaluateLicense(license)`（被拒返回 `kPermissionDenied`），并按输出名查找 `pred_score`（`[1|-1]`）和 `anomaly_map`（`[1|-1, 1, h, w]`），忽略 `pred_label`、`pred_mask` 等其它输出。
- **参数**：
  - `model_path`（必填字符串）：`model.onnx` 路径（按流程文件所在目录解析相对路径）；
  - `backend`（字符串，默认 `"auto"`）：传给 `Registry::createBackend` 的后端名；
  - `device`（字符串，默认 `"auto"`）：原样填入 `ModelSpec::device`（如 `"auto"`、`"cpu"`、`"gpu"`、`"gpu:0"`）；后端不支持时 `init()` 返回后端错误；
  - `precision`（字符串，默认 `"fp32"`）：原样填入 `ModelSpec::precision`（如 `"fp32"`、`"fp16"`）；换成 `gpu` 或 `fp16` 之前，务必先用金样本对比输出偏差；
  - `threshold`（浮点，默认 `0.5`，范围 `(0, 1]`，不允许 `0`）：归一化分数**严格大于**它判 `FAIL`，`<=` 判 `PASS`；不允许 `0` 是因 `Measurement` 约定上下限均为 `0` 时不做判定。
- **输入与输出**：
  - 输入：`image`（`Image`，支持 U8 / U16 / F32，1 / 3 / 4 通道）；
  - 输出：`result`（`AnomalyResult`，含 `score` 与 `heatmap`）、`score`（`double`，便于 `oi_cli bench` 统计和 PLC 输出）、`measurements`（`std::vector<Measurement>`，唯一一项 `anomaly_score`，单位为空，范围 `[0, threshold]`，进入总判定）。
  - 输入张量、预处理中间缓冲与后端输出张量均在 `init()` 预分配并在 `run()` 中复用；每次 `run()` 为输出热力图分配独立缓冲区，确保下游持有的上一帧热力图不会被下一次调用改写；分数或热力图含 `NaN` / 无穷大时返回 `kInternal`（不判 `PASS`）。
- **分数与热力图含义**：导出的图内置 anomalib `PostProcessor` 的归一化 `(s - θ) / (max - min) + 0.5` 并裁剪到 `[0, 1]`，归一化后 **`0.5` 即训练阶段确定的阈值**。`AnomalyResult::heatmap` 是 `h × w` 的单通道 F32 图，值域同样在 `[0, 1]`（`0.5` 为像素级阈值），以拉伸关系覆盖整张 `W × H` 输入图：热力图像素 `(u, v)` 对应输入图 `((u + 0.5) × W / w − 0.5, (v + 0.5) × H / h − 0.5)`。
- **阈值调节**：调大 `threshold` 更宽松，调小更严格。由于 anomalib 的 `F1AdaptiveThreshold` 可能把 `θ` 定在验证集最低分缺陷图本身（使其归一化后正好落在 `0.5` 附近并在严格 `> 0.5` 下漏检），建议验证时放入少量缺陷图，优先采用 `train_report.json` 给出的 `suggested_threshold`（良品最高原始分与缺陷最低原始分中点换算值），再按产线实测微调；无缺陷图时 `θ` 取验证集良品最高原始分，良品均不超过 `0.5`。
- **实测耗时**（macOS Apple M2 CPU，Release 构建，ONNX Runtime 1.32.0 CPU 执行提供器，输入 `392 × 392`，`oi_cli bench --warmup 3 --repeat 20`）：
  - `dinomaly-small`：均值 `241.8 ms`，p50 `236.4 ms`，p95 `275.0 ms`；
  - `dinomaly-base`：均值 `767.6 ms`，p50 `752.0 ms`，p95 `856.2 ms`；
  - `patchcore-small`（随机参数、特征库 `10000`）：均值 `179.3 ms`，p50 `178.3 ms`，p95 `180.4 ms`。
  - CPU 工控机优先选 `small`；更高节拍需求可减小输入尺寸（如 `--size 280`，须为 14 的倍数）或使用后续 GPU 后端。
- **示例流程**（仓库不包含模型权重，不设 CTest）：

  ```json
  {
    "format": "openinspect.flow",
    "version": 1,
    "name": "Dinomaly 缺陷检测示例",
    "inputs": [{"name": "image", "type": "Image"}],
    "nodes": [
      {
        "id": "detect",
        "op": "anomaly.dinomaly",
        "params": {
          "model_path": "models/dinomaly_small/model.onnx",
          "backend": "auto",
          "threshold": 0.5
        },
        "inputs": {"image": "input.image"}
      }
    ],
    "outputs": ["detect.result", "detect.score", "detect.measurements"]
  }
  ```

## 读文字（read.ocr）

`read.ocr` 和 `read.ocr_fixtured`（`plugins/read_ocr/`，依赖 `oi::text_region`，许可证 `Apache-2.0 AND Zlib`）用深度学习读印刷、喷码、激光刻的字，
中文、英文、数字都能读。模型是百度的 PP-OCRv6（Apache-2.0），打开 `OI_WITH_OCR_MODELS` 后随程序带，装好就能用。和别的深度学习算子一样，推理后端在 `init()` 里从宿主的注册表取。

- **步骤**：把区域转正裁出来 → 找字的模型找出每一行（DB：二值化、外接旋转矩形、往外扩）→ 每一行转正，高缩到 48 → 读字的模型读出内容（CTC：连着重复的算一个字）→ 按从上到下、从左到右排。
  后处理的参数照官方的 `inference.yml`。一张图最多读 200 行。
- **区域**：`center_x`、`center_y`、`width`、`height`、`angle_deg`，宽或高是 0 时用整张图。`angle_deg` 是文字从左到右的方向，图上看逆时针为正。
  `read.ocr_fixtured` 多一个输入 `poses` 和参数 `pose_index`，区域跟着位姿平移、旋转、缩放；没有这个位姿时什么都不读，不报错。
- **参数**：
  - `model`（默认 `"small"`）：`"tiny"` 最快，`"small"` 推荐，`"medium"` 最准但慢几倍；`"custom"` 用 `det_model_path`、`rec_model_path` 指的模型，旁边要有 `model.json`；
  - `layout`（默认 `"auto"`）：`"auto"` 在区域里找文字行；`"line"` 把整个区域当成一行字，不用找，快很多，位置固定或者跟随定位时用它；
  - `charset`（默认空）：只认这些字，可以写范围，如 `0-9A-Z/-`（两头的 `-` 是它自己）。空表示都认。O 和 0 分不清时有用。得分在限定的字里重新分；
    图上是别的字时不会悄悄丢掉，给最像的字和很低的得分。没列空格时，结果里没有空格；
  - `dot_pitch`（默认 0）：喷码这类点阵字相邻两个点的距离（像素）。模型是照笔画连着的字训练的，点稀的读不好，填了以后先模糊到点连起来再读；
  - `min_score`（默认 0.3）：最没把握的那个字的得分低于它时，整行不要；
  - `read_flipped`（默认开）：得分低于 0.8 时转 180° 再读一次，留平均得分高的；
  - `max_side`（默认 1280）：找字时图片长边最多多少像素。大图上的小字读不到时调大；
  - `box_threshold`（默认 0.45）：找字的把握；`backend`、`device` 同 `detect.rf_detr`。
- **输出**：`detections`（每行一个：`text` 是内容，`confidence` 是最没把握的那个字的得分，不算空格，`box` 是旋转矩形，`angle_deg` 是文字的方向，`contours` 是从文字左上角起顺时针的四个角）、
  `count`（行数）、`text`（全部内容，一行一个，换行隔开）。
- **空格不可靠**：字和字之间空得不多时，模型有时读出空格，有时不读。判定时最好不看空格，或者用 `charset` 不让它出现。
- **只支持固定尺寸的后端**（TensorRT）：找字的图放进 `max_side × max_side` 里，其余补 0；读字的按 320、640、1280 三种宽度各编译一个。
- **和官方 PaddleOCR 3.8.0 比**（同样的 `small` 模型，180 张合成图：印刷、点阵、拉丝面刻字、小字、任意角度、中文各 30 张，整行一字不差才算对）：本算子对 157 张，官方对 138 张。
  差别在任意角度那 30 张（28 比 10）：官方默认不看倒着的字。点阵的 30 张填了 `dot_pitch` 以后从 19 张提高到 25 张。
- **耗时**（云端 4 核 Xeon 2.1 GHz，Release，2448×2048 的图上 12 行字，第二次起）：OpenVINO 上 `tiny` 126 ms、`small` 288 ms、`medium` 1367 ms；ONNX Runtime 上 202、413、1749 ms。
  `layout` 为 `"line"` 时，`small` 读一行约 9 ms。
- **示例节点**：

  ```json
  {
    "id": "lot",
    "op": "read.ocr",
    "params": {"center_x": 1200.0, "center_y": 400.0, "width": 600.0, "height": 90.0, "charset": "0-9A-Z-"},
    "inputs": {"image": "input.image"}
  }
  ```

## 教字模读文字（read.ocr_font）

`read.ocr_font` 和 `read.ocr_font_fixtured`（`plugins/read_ocr_font/`，依赖 `oi::text_region`、`oi::ocr_font_file`，许可证
`Apache-2.0 AND Zlib AND MIT AND CC0-1.0`）不用深度学习：
先用现场的图教每个字长什么样，再把图上的字一个个分出来和教过的比。适合喷码机、激光打标机这类字体固定的字，速度快；没教过的字一般读成 `?`，不拿像的字顶替。
字体常换、背景乱、中文多时用 `read.ocr`。

- **步骤**：点阵字先模糊到点连成笔画 → 按附近的背景和反差分出笔画 → 连通块按高低归成行，估出一起歪多少（±6° 以内）→ 每一行转平、把字缩放到约 40 像素高 →
  在墨少的地方试着切开、断开的试着合起来，动态规划选总代价最小的分法 → 每个字缩到 20×28 和字模比。
- **得分**：整张小图的归一化互相关，加上差得最厉害的 3×3 小块差多少，所以 P 和 R、O 和 Q 这种只差一笔的也分得开；
  宽高比、在行里的高低对不上再扣分，逗号和撇号、大写 O 和小写 o 靠它分。整行一起变宽变窄（走速变了）不扣分。
- **参数**：区域五个参数、`pose_index`、`charset`、`dot_pitch` 同 `read.ocr`，其余：
  - `font_path`（默认空）：字模文件，空着时每个字都读成 `?`；
  - `polarity`（默认 `"auto"`）：`"dark"` 字比背景暗，`"light"` 字比背景亮，`"auto"` 自己判断，读得不好时反过来再读一次；
  - `min_score`（默认 0.5）：得分低于它的字读成 `?`。`read.ocr` 是整行不要，这里只影响那一个字。整行多半是 `?` 时当作没有字；
  - `min_height`（默认 8）、`max_height`（默认 0，不限）：字高的范围，像素；
  - `teach`、`teach_text`（高级参数）：教字用，见下。
- **输出**：`detections`、`count`、`text` 同 `read.ocr`（`confidence` 是最低的那个字的得分）；`chars` 是一个个字，`class_name` 是 `char`；
  `glyphs` 只在 `teach` 为 `true` 时有内容。
- **教字**：`teach` 设成 `true` 跑一次，`glyphs` 就是图上每个字的字模（JSON 数组，和 `chars` 一一对应），改好 `char` 以后存进字模文件的 `glyphs`。
  `teach_text` 写图上是什么，一行对一行，空格不算：每行按这个字数分开，连着的、断开的字也分得对，并且标上内容。
  行数或字数对不上时不标，照平常的办法读。同一个字可以教几次，留几个样子。
- **字模文件**：JSON，格式见 `docs/api/service-api.md` 3.28，放在工位文件旁边的 `fonts/`，在界面里教。读写都用 `oi/ocr_font_file.h`
  （检测服务也用它，存之前先检查）。每个样子存字、20×28 的灰度小图（16 档）、宽高比，和在行里的高低。
  点阵字教的时候和读的时候 `dot_pitch` 都要填，各按各的图填。
- **字要够大**：大写字母 20 像素高以上才可靠，不到 15 像素时错得多。0 和 O、8 和 B 在很多字体里只差一点点，用 `charset` 限定。
  空格按字距猜，判定时最好不看。
- **合成图上试的结果**（12 种字体，各教一张图，再各读 60 行大小、明暗、噪声、角度不一样的，整行一字不差才算对，不看空格）：720 行读对 685 行；
  其中一种字体故意只有 11~14 像素高，60 行对 41 行，其余 11 种 660 行对 644 行。错的多半是读成 `?`，不是读成别的字。
- **耗时**（云端 4 核 Xeon 2.1 GHz，Release）：框住一行约 5 ms；2448×2048 的整张图上 12 行约 205 ms。

## 相机（oi/camera.h）

取图在流程外面做：程序打开相机、取到一帧，放进流程的输入（例如 `input.image`），再运行流程。一台相机在整个运行期间
只打开一次，触发模式下等待超时是正常情况，这些都不适合放进每次检测都执行一遍的算子里。

- 相机驱动插件命名为 `acquire.<方式>`，例如 `acquire.aravis`（用 Aravis 直连 GigE Vision、USB3 Vision 相机）、
  `acquire.gentl`（通过相机厂商自带的驱动），在 `oi_register_plugin()` 里调用 `Registry::addCameraDriver()`。注册时和算子一样检查许可证（LGPL 的 Aravis 只能动态链接，
  允许注册），名字必须以 `acquire.` 开头，不能重名。`Registry::createCameraDriver()` 按名字创建驱动实例，驱动在本机
  不可用（例如找不到运行库）时返回 `kUnavailable`。
- 驱动的 `enumerate()` 列出相机，`open()` 按 `CameraDeviceInfo::id` 打开一台（GigE 相机也可以写 IP 地址，驱动支持时）。
  `CameraOpenSpec::options` 放驱动专用的选项，键名写成 `<驱动短名>.<选项>`，规则和推理后端的 `ModelSpec::options` 相同。
- 参数一律用 GenICam 标准特性名（SFNC）和字符串值读写，例如 `setFeature("ExposureTime", "5000")`、
  `setFeature("TriggerMode", "On")`、`executeCommand("TriggerSoftware")`。相机没有这个特性返回 `kNotFound`，
  值不对返回 `kInvalidArgument`，当前不可写（例如采集中改 `Width`）返回 `kFailedPrecondition`。
- `getFeatureRange()` 取数值特性现在能设的上限、下限、步长和单位，“调曝光”（任务 042）拿它画滑块。它有默认实现（返回
  `kFailedPrecondition`），驱动不会取范围时可以不写。
- `start()` 之后反复调用 `grab(timeout_ms, &frame)`：
  - 超时返回 `kDeadlineExceeded`。触发模式下没有触发信号时这是正常情况，接着再调用即可；
  - 相机断开或者不再响应返回 `kUnavailable`，这时析构相机实例，重新 `open()`；
  - 不完整的帧（丢包）驱动直接丢掉，调用方从 `Frame::frame_id` 不连续发现丢帧。
- `Frame::image` 的 `camera_id` 是相机的 ID，标定文件里的 `camera_id` 要和它一致；`timestamp_ns` 是主机收到这一帧时
  `std::chrono::steady_clock` 的读数（纳秒），用来统计从取图开始的节拍。`device_timestamp` 是相机自己的时钟（纳秒），
  不同相机的时钟互不同步。
- 驱动可以零拷贝地把内部缓冲区交给 `Frame::image`，在最后一个引用释放时收回，所以长时间拿着很多帧会让驱动没有空的
  缓冲区而丢帧。缓冲区个数用 `CameraOpenSpec::buffer_count` 设置。交出的图在相机析构以后仍然有效。
- 相机实例不是线程安全的，一台相机由一个线程使用。宿主不卸载插件，相机实例可以比驱动对象活得久。
- 同一台相机同时只能打开一次，已经被本进程或别的程序打开时 `open()` 返回 `kUnavailable`。

**多台相机**：软件不限数量。

- 不同的相机实例可以在不同线程里同时使用，驱动负责保护它内部共享的状态。同一个驱动实例的 `enumerate()`、`open()`
  不要从多个线程同时调用：启动时在一个线程里打开全部相机，再把每台相机交给自己的线程。
- 各自独立的工位：每台相机一个线程，取图后运行这个线程自己的流程实例（算子不是线程安全的，见上文）。
- 同一个工件的几个视角：写在一个工位里，一个线程从每台相机各取一帧，凑齐了放进同一个流程的几个图像输入（例如
  `input.top`、`input.side`），跑一次，算一件。怎么凑见“工位文件”里的“几台相机拍同一个工件”。
- 实际能接几台由硬件决定：网络带宽（一个千兆网口约 110 MB/s，一台 500 万像素黑白相机 20 帧/秒就要 100 MB/s，
  所以一台相机一个网口，并开巨型帧）、收包占用的 CPU、推理的吞吐（深度学习模型共用 GPU 或 CPU）、内存（每台相机
  `buffer_count` 乘以单帧大小）。

像素格式统一换成下面几种 `oi::Image`，算子不用关心相机的原始格式：

| 相机的 `PixelFormat` | `oi::Image` |
|---|---|
| `Mono8` | U8 单通道 |
| `Mono10`、`Mono12`、`Mono14`、`Mono16`（包括打包格式，例如 `Mono12p`） | U16 单通道，数值左移到 16 位的高位（`Mono12` 的 4095 变成 65520） |
| `BayerRG8`、`BayerGR8`、`BayerGB8`、`BayerBG8` | U8 三通道 B、G、R，由驱动做去马赛克 |
| `RGB8`、`BGR8` | U8 三通道 B、G、R |
| 其它 | `start()` 返回 `kInvalidArgument`，错误信息写明格式名 |

16 位数据左移到高位，是为了让 U16 的满量程总是 65535：阈值和深度学习的预处理（U16 先整除 257）不用随相机的位深变。

典型用法：

```cpp
std::unique_ptr<oi::ICameraDriver> driver;
oi::Status st = registry.createCameraDriver("acquire.aravis", &driver);
oi::CameraOpenSpec spec;
spec.id = "192.168.1.20";  // 或者 enumerate() 给的 id
std::unique_ptr<oi::ICamera> camera;
st = driver->open(spec, &camera);
st = camera->setFeature("TriggerMode", "On");
st = camera->setFeature("TriggerSource", "Line0");
st = camera->start();
oi::Frame frame;
while (running) {
    st = camera->grab(1000, &frame);
    if (st.code() == oi::StatusCode::kDeadlineExceeded) continue;  // 还没有触发信号
    if (!st.ok()) break;                                           // 相机断开等，重新打开
    ctx.set("input.image", frame.image);
    st = flow.run(ctx);
}
```

**`acquire.aravis`**（`plugins/acquire_aravis/`，在 `OI_WITH_ARAVIS=ON` 且 `OI_WITH_OPENCV=ON` 时编译，动态链接 LGPL 的 Aravis、GLib 和 libusb）：

- 支持 GigE Vision 和 USB3 Vision；macOS 上只有 GigE Vision（原因见任务单 038）。测试与演示时，打开以 `Fake_` 开头的 ID 例如 `Fake_1`
  会启用 Aravis 内置模拟相机，`enumerate()` 不列出它。
- USB3 相机的 ID 是“厂商-型号-序列号”，取自相机的 USB 描述符，换 USB 口、重新上电都不变。
- 查找 USB3 相机不用 Aravis 的列表，插件自己用 libusb 查（`usb_cameras.cpp`）：接上了但打不开的也列出来，`CameraDeviceInfo::problem`
  写明原因（Windows 上没有 WinUSB 驱动、被别的程序占着，Linux 上没有权限）。本进程正开着的相机不去碰它，照样列出来。
  Linux 上被别的程序占着要到 `open()` 时才知道。
- USB3 相机拔掉时系统不一定通知到，所以等不到图时每秒读一次相机的寄存器，读不到就返回 `kUnavailable`。
- USB3 的一帧少了一截时，后面的数据会错位，Aravis 自己对不齐；插件发现以后停下再重新开始取图，帧号接着往后数，中间丢的帧
  看得出来。
- 支持的像素格式：`Mono8`、`Mono10`/`12`/`14`/`16`、`Mono10p`/`Mono12p`、`Mono10Packed`/`Mono12Packed`（打包格式要求每行“宽 × 每像素位数”为 8 的倍数）、`BayerRG8`/`BayerGR8`/`BayerGB8`/`BayerBG8`（由 OpenCV 去马赛克为 BGR）、`RGB8`/`RGB8Packed`、`BGR8`/`BGR8Packed`。
- `getFeatureRange()` 的步长只在相机的描述文件给这个特性写了 `Inc` 时才给：没写时 Aravis 拿后面那个寄存器的步长套换算公式，
  公式里有加减、对数时是错的。换算公式递减的（寄存器越大增益越小），Aravis 给的上限、下限是反的，插件换回来。
- `CameraOpenSpec::buffer_count` 为 0 时默认分配 8 个帧缓冲区；打开 GigE 相机后会自动调用 `arv_camera_gv_auto_packet_size` 协商包大小（协商失败不算错误）。
- 现场注意：
  - 一台相机接一个网口，并在网卡上开启巨型帧（Jumbo Frames）；
  - Windows 防火墙可能挡住相机发来的 UDP 图像包（GVSP），需要给程序放行；
  - 相机和对应网卡的 IP 要在同一网段；
  - Windows 上 USB3 相机要换成 WinUSB 驱动才能用，步骤见 `docs/install-windows.md` 第 10 节；
  - Linux 上要有读写 USB 设备的权限（按相机的厂商编号加一条 udev 规则：`SUBSYSTEM=="usb", ATTR{idVendor}=="<编号>", GROUP="plugdev", MODE="0660"`）。

**`acquire.gentl`**（`plugins/acquire_gentl/`，编译条件和 `acquire.aravis` 一样，装在同一个组件里）：通过相机厂商软件自带的 GenTL 驱动
（扩展名 `.cti` 的动态库）取图，任务 043。网口和 USB3 相机优先直连，它给直连不了的用：接采集卡的、不想换 WinUSB 驱动的 USB3 相机。

- 驱动由用户自己装，仓库和安装包里都没有。接口声明 `gentl_api.h` 照 EMVA 公开的 GenTL 1.6 标准自己写，不要换成 GenICam 官方的 `GenTL.h`（许可证不在白名单）。
- 按环境变量 `GENICAM_GENTL64_PATH`（厂商的安装程序写的）找 `.cti`；设了 `OI_GENTL_PATH` 就只看它。里面写目录或者文件，Windows 上用分号隔开，别的系统用冒号。
  一个都没有时 `available()` 是 `false`。第一次 `enumerate()` 或 `open()` 才加载。
- 一家的驱动出错时，`enumerate()` 返回的错误写明是哪个文件，`*out` 里照样有别家找到的相机。
- 相机的 ID 是“厂商-型号-序列号”，和直连时一样；没有序列号或者几台的序列号都一样时用驱动给的 ID。同一台相机被几个驱动、几块网卡找到时只列一次，
  依次看：本进程开着的、能打开的、相机和驱动是同一家的。
- 相机参数：从驱动取相机的描述文件（寄存器里、电脑上的文件，可以是 zip），交给 Aravis 解析，读写寄存器转给驱动。读写参数、换算范围的代码和
  `acquire.aravis` 是同一套（`plugins/common` 的 `oi::genicam_features`、`oi::camera_pixels`），像素格式也一样。
- 取图：每台相机一个线程等“新图”事件，记下时间排进队列。GenTL 整张图收完才通知，所以 `Image::timestamp_ns` 比直连的晚一张图的传输时间。图转换完马上把
  缓冲区还给驱动。不完整的、数据不够一张图的丢掉，帧号照旧往后数。1 秒没有图时读一次寄存器，读不到返回 `kUnavailable`。
- 更新相机列表、打开和关闭都在同一把锁里：GenTL 不许同时更新。取图不用这把锁。
- 驱动和传输层打开以后到程序退出都不关，只关接口和相机：有的厂商的驱动关了就再也打不开。驱动自己报错、又没有相机开着时才关掉重开。
- 厂商的驱动在本进程里运行，它崩溃整个程序跟着崩，这是 GenTL 本身的限制。
- 测试用 `tests/plugins/fake_gentl.cpp` 编出来的假驱动，它会查出没按标准用的地方。

**`acquire.test_pattern`**（`tests/test_pattern/`，只给测试和演示用，不随发行版）：不接相机也能连续出图。
编译测试时输出到 `bin/test_plugins/`，同一目录里还有一份 `example_threshold`，`oi_cli live` 和 `oi_station`
可以直接用这个目录当插件目录：

- 相机 ID 是 `pattern-1` ~ `pattern-64`（`enumerate()` 只列前 4 台）；特性有 `Width`、`Height`、
  `PixelFormat`（`Mono8`、`Mono16`、`BGR8`）、`AcquisitionFrameRate`（默认每秒 10 帧），软件触发用的几个，和曝光、增益、
  自动曝光、自动增益。图的亮度平时不变；`SceneLight` 设成 `Real` 时像真相机一样跟着曝光和增益变，演示“调曝光”用。
- 图是暗的渐变加网格线，中间一行有个亮块从左往右走。亮块每 4 帧有一帧变大，配合
  `tests/data/cli/count_bright.json` 每 4 帧出一次 FAIL。示例工位文件：

```sh
./build/dev/bin/oi_cli live tests/data/cli/live_test_pattern.json --plugins build/dev/bin/test_plugins
```

## 工位文件（格式版本 1、2）

连续运行时，一台检测机上有几个工位、每个工位用哪台相机、跑哪条流程、存不存图，写在工位文件里（UTF-8 编码的 JSON），
由 `oi::loadStationFile()`（`oi/station.h`）读取。流程文件只管“怎么检测”，工位文件把流程和相机绑在一起，
同一个流程文件可以给几个工位用。版本 2 只比版本 1 多一样：一个工位可以有几台相机（见下面的“几台相机拍同一个工件”）。

```json
{
  "format": "openinspect.station",
  "version": 1,
  "name": "一号线",
  "stations": [
    {
      "id": "top",
      "flow": "flows/top.json",
      "cameras": [
        {
          "input": "image",
          "driver": "acquire.aravis",
          "id": "192.168.1.20",
          "features": [
            {"name": "ExposureTime", "value": "5000"},
            {"name": "TriggerSelector", "value": "FrameStart"},
            {"name": "TriggerMode", "value": "On"},
            {"name": "TriggerSource", "value": "Line0"}
          ]
        }
      ],
      "save_images": {"when": "ng", "dir": "images/top", "max_files": 2000, "ok_every": 100}
    }
  ],
  "records": {"keep_days": 90, "image_keep_days": 30, "image_max_gb": 20}
}
```

顶层的键：

| 键 | 必填 | 说明 |
|---|---|---|
| `format` | 是 | 固定为 `"openinspect.station"` |
| `version` | 是 | 格式版本，目前只有 `1` |
| `name` | 否 | 名称，例如产线名 |
| `stations` | 是 | 工位数组，至少一个 |
| `records` | 否 | 运行记录和记录里的图保留多久，见下面 `records` 的键。只有检测服务 `oi_station` 用，`oi_cli live` 不管 |
| `description`、`ui` | 否 | 同流程 JSON，程序不读 |

工位的键：

| 键 | 必填 | 默认值 | 说明 |
|---|---|---|---|
| `id` | 是 | | 工位 ID：字母、数字、下划线，不以数字开头，文件内唯一 |
| `flow` | 是 | | 流程文件路径，相对路径按工位文件所在的目录解析 |
| `cameras` | 是 | | 相机数组。版本 1 每个工位正好一台；版本 2 可以有 1~8 台，拍的是同一个工件，见下面的“几台相机拍同一个工件” |
| `pair_window_ms` | 否 | 50 | 几台相机由接线触发时，到达时间相差不超过这么多毫秒的算同一件（1~10000）。只有一台相机时不能写 |
| `grab_timeout_ms` | 否 | 1000 | 每次 `grab()` 最多等多少毫秒（10~60000）。等不到帧不算出错，这个值只决定停止运行时多快退出。相机的 `trigger` 为 `"command"` 时，也是给了信号以后最多等多久的图，要比曝光加传图的时间长；几台相机的工位，定时拍照和接线触发时也是一件最多等多久的图 |
| `reconnect_interval_ms` | 否 | 2000 | 相机打不开（启动时还没上电，或者运行中断开）时，每隔多少毫秒再试一次（100~600000） |
| `save_images` | 否 | 不存 | 存图，见下表 |
| `description`、`ui` | 否 | | 程序不读 |

相机的键：

| 键 | 必填 | 默认值 | 说明 |
|---|---|---|---|
| `input` | 否 | `"image"` | 取到的图放进流程的哪个输入（`input.<名称>`），流程里这个输入的类型必须是 `Image`。几台相机的工位里各不相同（只差大小写也不行），也是这台相机在接口、界面和存图文件名里的名字 |
| `driver` | 是 | | 相机驱动名，例如 `"acquire.aravis"` |
| `id` | 是 | | 相机 ID 或 IP，原样交给驱动的 `open()` |
| `buffer_count` | 否 | 0 | 驱动的帧缓冲区个数（0~1024），0 表示用驱动的默认值 |
| `options` | 否 | | 驱动专用的选项，值都是字符串，规则同 `CameraOpenSpec::options` |
| `features` | 否 | | 打开相机后、开始采集前按顺序设置的参数，每项 `{"name": 特性名, "value": 字符串}` |
| `trigger` | 否 | `"camera"` | 什么时候拍。`"camera"`：程序不管，相机连续出图，或者由接到相机上的线触发（在 `features` 里设），来一帧检测一帧。`"command"`：等信号，PLC、OPC UA、HTTP 接口或者界面给一次信号才拍一张，见下面的“等信号拍照”。几台相机的工位里每台都写一样的 |
| `software_trigger_interval_ms` | 否 | 0 | 大于 0 时，每隔这么多毫秒对相机执行一次 `TriggerSoftware`（0~3600000），用于测试和演示，相机要先在 `features` 里设成软件触发；0 表示不发。`trigger` 为 `"command"` 时必须是 0。几台相机的工位里每台都写一样的，程序自己把相机设成软件触发，每次让几台一起拍 |
| `description` | 否 | | 程序不读 |

`save_images` 的键：

| 键 | 必填 | 默认值 | 说明 |
|---|---|---|---|
| `when` | 是 | | `"never"` 不存；`"ng"` 总判定为 FAIL 或者流程出错时存；`"all"` 每张都存 |
| `dir` | `when` 不是 `"never"` 时必填 | | 存图目录，相对路径按工位文件所在的目录解析 |
| `max_files` | 否 | 1000 | 本工位存的图在目录里最多保留多少张（0~100000000），超出时删掉本工位最旧的；0 表示不限。几台相机的工位，一件的几张一起删，不会只剩一半 |
| `ok_every` | 否 | 0 | OK 件抽样存图（0~1000000），只有 `when` 为 `"ng"` 时可以不是 0：没按 `"ng"` 存的件（总判定为 PASS 或无判定）每这么多件存一张，留着以后对比。每次开始运行后存这类件里的第 1、N+1、2N+1……件。0 表示不存 |

`records` 的键（任务 026；每项为 0 表示不限，超了从最旧的删）：

| 键 | 必填 | 默认值 | 说明 |
|---|---|---|---|
| `keep_days` | 否 | 90 | 运行记录留多少天（0~36500）。删记录时连它的图一起删 |
| `image_keep_days` | 否 | 30 | 记录里的图留多少天（0~36500）。删图不删记录，记录里的 `image` 变成 `null` |
| `image_max_gb` | 否 | 20 | 记录里的图总共最多多少 GiB（0~1000000，1 GiB = 2^30 字节）。只算服务存下并记在库里的图，目录里别的文件不算 |

规则：

- 参数值一律写成字符串（GenICam 的值都按字符串读写），例如 `"5000"`、`"On"`。有先后依赖的参数要按顺序写，
  例如先 `TriggerSelector` 再 `TriggerMode`，先 `PixelFormat` 再 `Width`。
- 同一台相机（驱动名和 `id` 都相同）不能写两次，不管是不是同一个工位。同一台相机一个写 IP、一个写 ID 时读文件发现不了，
  运行开始时第二次打开会失败。
- 读文件时检查：JSON 语法（报行号和列号）、未知的键、缺少的键、类型和取值范围、重复的工位 ID、重复的相机、同一个工位里重名的 `input` 和不一样的拍照方式。
  相机在不在、流程文件能不能加载、流程的输入和相机对不对得上，在运行开始时检查。
- 以后加功能时提高 `version`，读文件时拒绝不认识的版本。版本 2（任务 040）加了一个工位几台相机，旧版本的程序打开这种文件
  会报版本不认识，不会只用其中一台相机。只加可选的键、没写时的行为说得清楚的
  （任务 026 的 `records`、`ok_every`）不提高 `version`；旧版本的程序读到新键报未知的键。

运行时的约定（连续运行的程序都照这个做，第一个是 `oi_cli live`，见任务单 018）：

- 启动时在一个线程里为每个工位加载一份流程、创建相机驱动、打开相机并按顺序设置参数。流程的每个输入都要接
  一台相机，类型都要是 `Image`。加载流程、创建驱动、设置参数失败是配置写错了，报错退出，错误信息带工位 ID；
  打开相机失败（相机还没上电、网线没插）不退出，由工位线程每隔 `reconnect_interval_ms` 再试。
- 然后每个工位一个线程：反复 `grab()`，等不到帧就接着等；取到一帧就用新的（或清空的）`Context`，把图放进
  `input.<名称>`，运行流程。结果由流程里的输出节点（例如 `io.modbus_tcp`）写给 PLC，工位本身不写。
- `grab()` 返回 `kUnavailable` 或其它错误时，关掉相机，每隔 `reconnect_interval_ms` 重新打开、重新设置参数、
  开始采集，直到成功或者停止运行。重连时设置参数失败只记一次错误，关掉相机等下一次。
- 流程出错只记一次错误，工位接着运行。这一件的结果写不进 PLC，PLC 按看门狗超时处理（见 [io-modbus-tcp.md](io-modbus-tcp.md)）。
- 等信号拍照（`trigger` 为 `"command"`，任务 034），只有 `oi_station` 能收信号，`oi_cli live` 启动时报错：
  - 设完 `features` 以后，程序把相机设成软件触发（`TriggerMode` 为 `On`、`TriggerSource` 为 `Software`，`features` 里写的
    被盖掉；写了 `TriggerSelector` 时用写的那个）。
  - 相机连着、上一件做完了，才能收下一个信号；这以外来的信号当场拒绝，不排队。没有信号时相机送来的帧丢掉，不检测。
  - 收到信号后先丢掉没人要的旧帧，执行一次 `TriggerSoftware`，取到的第一帧就是这一件。等了 `grab_timeout_ms` 还没有，这个信号
    就算没拍成，停止再重新开始采集，迟到的帧不会算到下一件上。
  - 每个收下的信号最后都有一个答复：检测完了，或者没拍成和原因（没有图、相机断开、停止运行）。
- 几台相机的工位见下面的“几台相机拍同一个工件”。
- 总判定和 `oi_cli run` 相同：流程输出的测量里有一项 FAIL 就是 FAIL，否则有 PASS 就是 PASS，都没有时为无判定。
- 存图放在单独的线程里，不拖慢检测；来不及存时丢掉这一张并计数。`ok_every` 抽样按工位计数，`oi_cli live` 和
  `oi_station` 都照做（两个程序用同一个存图线程）。
- 运行记录（每件一条，带存下的图）只有 `oi_station` 记，按顶层的 `records` 保留，见接口文档 3.13 和任务单 026。

### 几台相机拍同一个工件（格式版本 2）

一个工件要从几个方向看（顶面、侧面、背面）时，把几台相机写在一个工位里（任务 040）。每台拍一张，凑齐了放进同一条流程的几个输入，
流程跑一次，所以一件只有一个总判定、一条运行记录、一次写给 PLC 和 MES 的结果。

```json
{
  "id": "box",
  "flow": "flows/box.json",
  "cameras": [
    {"input": "top", "driver": "acquire.aravis", "id": "192.168.1.20", "trigger": "command"},
    {"input": "side", "driver": "acquire.aravis", "id": "192.168.2.20", "trigger": "command"}
  ]
}
```

流程的 `inputs` 要和相机一一对应，名字就是相机的 `input`：`[{"name": "top", "type": "Image"}, {"name": "side", "type": "Image"}]`。
第一台相机是主相机：只能给一张图的地方（帧号、缩略图）用它的。

几台相机的图怎么凑成一件，看拍照方式。几台相机的拍照方式都一样：

| 拍照方式 | 怎么写 | 怎么凑 |
|---|---|---|
| 等信号拍照 | 每台 `"trigger": "command"` | 收到一个信号，按文件里的顺序让每台各拍一张，每台取到的第一帧就是这一件 |
| 定时拍照 | 每台 `software_trigger_interval_ms` 大于 0 | 同上，只是到点自己拍。调试、演示用 |
| 接线触发 | 每台在 `features` 里设成接线触发，同一个触发信号接到每台相机 | 按到达时间（`Image::timestamp_ns`）凑，见下 |

相机各自连续出图（没有触发）的几台相机凑不成一件：各拍各的，不是同一个时刻。界面上不给选。

等信号拍照和定时拍照（程序叫相机拍）：

- 设完 `features` 以后，程序把每台相机都设成软件触发，同“等信号拍照”。
- 拍之前先丢掉每台相机没人要的旧帧，再对每台执行一次 `TriggerSoftware`。几台之间差几毫秒，工件要停稳了再拍。
- 从最后一台执行完起，最多等 `grab_timeout_ms`。有一台没有图，这一件就算没拍成（不拿凑不齐的图去检测），写明是哪几台没有图；
  每台相机都停止再重新开始采集，迟到的帧不会算到下一件上。

接线触发：

- 每台相机各排各的队，看每台最前面那一帧。和其中最早到的那帧相差不超过 `pair_window_ms` 的是同一件；每台相机都有，这一件就凑齐了。
- 还有相机没有图时先等，从最早那帧到的时候算起最多等 `grab_timeout_ms`（到达时间从第一个数据包算，大图还要传一会儿，所以不能只等
  `pair_window_ms`）。流程跑得慢、几件排着队时，已经到了、还没取的帧要先取出来看，不能误判成没有图。
- 缺了几台相机的（那几台最前面的帧晚了不止 `pair_window_ms`，或者等到时间还没有图），这一件算没拍成，写明缺哪几台，凑到的几张一起丢掉；
  后面的接着凑，不会一直错下去。
- `pair_window_ms` 要比几台相机的图先后到的时间差长（曝光时间不一样、相机设了错开传图都会差），比两件之间的时间的一半短，不然少了
  一张图时会把前后两件的图凑到一起。程序记着这次运行里凑成的件最多差多少、同一台相机前后两帧最短隔多少，间隔不到 `pair_window_ms`
  的两倍时写一次警告日志，界面上也提醒（接口文档 3.6 的 `pairing`）。

其余的规则：

- 每台相机各自打开、断线重连，只重连断开的那台。全部连着才检测；有一台没连上时，别的相机送来的帧丢掉，等信号的工位不收信号。
  最后一台连上以后，先丢掉每台已经到了的帧再开始。工位的状态取最差的那台。
- 没拍成的件不跑流程，不记运行记录，流程里的输出节点（例如 `io.modbus_tcp`）也不写：接线触发时 PLC 按看门狗超时处理，同丢了一帧；
  等信号拍照时照旧有答复（没收到图）。都计入 `missed_triggers`。
- 工件编号按这一件最早的图像时间戳对应（等信号拍照时按收到信号的时间）。图像延迟始终取本件最早的图像时间戳，与主相机的排列和触发方式无关。
- `dropped_frames` 是几台相机丢帧数的和。
- 存图：一件的几张一起存、一起丢、一起删。文件名在判定后面加相机的名字：`<年月日>_<时分秒>_<毫秒>_<工位ID>_<序号>_<判定>.<input>.png`。
- 一台相机的工位，行为、文件名和接口都和版本 1 一样。

## 命令行工具 oi_cli

- `oi_cli [插件目录]`：列出插件提供的算子和推理后端（名字、版本、优先级与本机是否可用）。每个算子下面列出中文名和参数，
  一个参数一行：类型、默认值、范围、单位、可选值、是否 `advanced` 和中文名，例如
  `timeout_ms: int = 1000, range [1, 60000], unit ms, advanced  超时`。插件目录默认是当前工作目录下的 `plugins`。
- `oi_cli run <流程.json> <图片> [--plugins <插件目录>]`：加载插件，用一张图片运行流程，打印流程的各个输出、
  每个节点的耗时和总判定。流程必须有且只有一个 `Image` 类型的输入。
- 流程（工位）文件旁边有 `python/` 目录时，`run`、`bench`、`live` 先登记里面的 Python 算子（见下文“Python 算子”）。
  `--python-dir <目录>` 换一个脚本目录，列出算子时也能用；`--python <解释器>` 不用自带的 Python，开发时用。

```sh
./build/dev/bin/oi_cli run tests/data/cli/count_bright.json tests/data/cli/bright6.pgm --plugins build/dev/bin/plugins
```

- 总判定只看流程输出里的测量：有一项 FAIL 就是 FAIL，否则有 PASS 就是 PASS，都没有时为 `-`。
- 退出码：0 表示运行成功且总判定不是 FAIL，1 表示出错，2 表示总判定为 FAIL，方便脚本调用。
- 不带 OpenCV 编译时只能读 PGM/PPM；用 `-opencv` 预设编译时还能读 PNG、JPEG、BMP 等。
- 位姿有物理坐标时（经过 `calib.to_world`，或卡尺给定了 `calibration_path`），同时打印 `x_mm`、`y_mm`。
  卡尺（`measure.caliper`、`measure.caliper_fixtured`）给了 `calibration_path` 就直接输出毫米测量值与边缘毫米坐标，
  无需再接 `calib.to_world`（示例流程 `tests/data/cli/caliper_direct_mm.json`；另见 `tests/data/cli/caliper_mm.json`）。
  找圆示例流程见 `tests/data/cli/find_circle.json`（配合成图 `tests/data/cli/circle128.pgm`）；
  找线接几何测宽示例流程见 `tests/data/cli/find_line_width.json`（配合成图 `tests/data/cli/bar160.pgm`）。
- Windows 上命令行参数按 UTF-8 传入（见 `apps/oi_cli/oi_cli.manifest`，需要 Windows 10 1903 或更新），
  中文路径可以直接用；要在控制台里正常显示中文输出，先执行 `chcp 65001`。

`oi_cli calibrate`：用棋盘格图片标定相机内参、畸变和测量平面，写出标定文件（只在用 `-opencv` 预设编译时可用）。

```sh
./build/dev-opencv/bin/oi_cli calibrate --board 11x8 --square 5 --plane plane.png --out cam1.calib.json \
    --camera-id cam1 views/*.png
```

- `--board <列>x<行>`：棋盘格内角点的个数，列是每行的角点数，行是每列的角点数。两者必须不同，标定板的方向才是唯一的。
  `--square`：格子边长（毫米）。
- 末尾的图片：标定板在视野里各个位置、各种倾斜的图片，建议 10 张以上，覆盖整个视野，倾斜 15° 到 30°。
  `--plane`：一张平放在测量平面上的标定板图片，确定测量平面的位置，也参与内参标定。这张图片里的标定板
  尽量放在视野中间、占的面积尽量大：离标定板越远，平面位置的误差带来的换算误差越大。
- 测量平面坐标系：x 沿一行角点的方向，y 沿一列角点的方向，与图像同手性（z 轴背向相机）；
  满足这一条的排法有两种，原点分别在对角的两个内角点上，取离图像左上角近的那个。
  平面图片里让一行角点大致水平，原点就是左上角的内角点，x 向右，y 向下，与图像一致。
- 测量平面就是平面图片里标定板的上表面。被测面和它不在同一高度时（例如标定板有厚度），换算出的毫米会有误差。
- 角点先用 `findChessboardCorners` 找，找不到再用 `findChessboardCornersSB`，都用 `cornerSubPix` 精修；
  找不到棋盘格的图片跳过并列出来，平面图片找不到则报错。
- 打印重投影误差（像素）、内参和畸变。重投影误差一般应小于 0.1 像素，明显偏大时检查图片是否模糊、
  标定板是否平整、`--square` 是否写对。合成图片上（视野约 100 mm、约 0.05 mm/像素）重投影误差约 0.03 像素，
  整个视野里像素换算到毫米的误差小于 0.005 mm（`tests/opencv/test_calibrate.cpp`）。
- 退出码：0 表示成功，1 表示出错。

`oi_cli bench`：在一批图片上重复运行流程，统计各输出字段的离散程度（均值、样本标准差、最值、极差）以及每个节点和总流程的耗时（均值、`p50`、`p95`、`max`）。

```sh
./build/dev-opencv/bin/oi_cli bench tests/data/cli/find_circle.json tests/data/cli/circle128.pgm \
    --plugins build/dev-opencv/bin/plugins --repeat 100 --warmup 1 --csv result.csv
```

- 图片参数可以给多个文件，也可以给目录（不递归，按文件名排序，自动按当前构建支持的图片扩展名过滤，支持 UTF-8 中文路径）。
- `--repeat N`：每张图读一次并连续运行 N 次（默认 1，范围 1~1000000，总运行次数 图片数 × N 不超过 1000000）；`--warmup M`：正式统计前用第一张图预热 M 次（默认 1，范围 0~1000），预热和读图耗时不计入统计。
- `--csv <文件>`：以 UTF-8（带 BOM）写出长格式逐次明细（`run,image,output,index,field,unit,value`），包含所有有限数值字段与耗时行，可直接用 Excel 或脚本进一步分析。
- 统计范围覆盖 `Pose2D`、`Line2D`（中点、方向角、rms、score）、`Circle2D`、`Measurement`（按测量名并计 PASS / FAIL / 不判定次数）、`double`、`std::int64_t`；角度字段按首个有效值展开后统计。总判定为 FAIL 不算运行出错，全部运行成功时退出码为 0，参数错误、读图失败或节点报错时退出码为 1。

`oi_cli cameras` 与 `oi_cli grab`：列出相机驱动和在线相机，或者直接从相机抓图存盘（用于现场连机验证和采样本；`grab` 写 PNG 需要用 `-camera` 或 `-opencv` 预设编译）。

```sh
./build/dev-camera/bin/oi_cli cameras --plugins build/dev-camera/bin/plugins
./build/dev-camera/bin/oi_cli grab --driver acquire.aravis --camera 192.168.1.20 \
    --feature ExposureTime=5000 --feature PixelFormat=Mono8 --count 10 --out shots \
    --plugins build/dev-camera/bin/plugins
```

- `oi_cli cameras [--plugins <目录>]`：列出已注册的相机驱动（版本、本机是否可用、许可证）以及每个驱动 `enumerate()` 找到的相机（ID、厂商、型号、序列号、接口、IP），现在打不开的写明原因。
- `oi_cli grab --driver <驱动> --camera <ID 或 IP> [--feature <名>=<值>]... [--count <N>] [--trigger software] [--timeout <毫秒>] --out <目录> [--plugins <目录>]`：
  - 按命令行给出的顺序调用 `setFeature()` 配置参数；`--trigger software` 会在未显式指定 `TriggerSelector` 和 `TriggerMode` 时先关闭 `AcquisitionStart`/`FrameBurstStart`/`FrameStart`，再按 `FrameStart` → `FrameBurstStart` → `AcquisitionStart` 选中第一个受支持的触发选择器设为 `TriggerMode=On`（没有 `TriggerSelector` 时直接设 `TriggerMode=On`），未指定 `TriggerSource` 时设为 `Software`，并在每帧 `grab()` 前执行一次 `TriggerSoftware`；
  - `start()` 后抓取 N 帧（默认 1，超时默认 5000 ms），逐帧打印帧号、尺寸、位深与上一帧间隔。保存文件命名规则：帧号非 0 时存成 `<目录>/frame_<帧号>.png`，相机不提供帧号（`frame_id == 0`）时按取图序号（从 1 开始）存成 `<目录>/frame_seq<序号>.png`（U16 自动存成 16 位 PNG，支持 UTF-8 中文目录）；
  - 结束时打印抓帧数与丢帧数（按帧号不连续累计）；存 PNG 和取图在同一个线程里执行，帧率较高时出现的丢帧可能是存盘太慢造成的，不一定是网络问题。参数错误、打开/配置/超时或写盘失败时退出码为 1。

`oi_cli live`：按工位文件（见“工位文件（格式版本 1、2）”）连续取图、运行流程、按需异步存图与定时打印统计。用它检查软件耗时，现场另测从触发到结果有效的完整节拍。

```sh
./build/dev-camera/bin/oi_cli live station.json --plugins build/dev-camera/bin/plugins \
    --stats-interval 10
```

- `oi_cli live <工位文件> [--plugins <目录>] [--cycles <N>] [--duration <秒>] [--stats-interval <秒>] [--quiet]`：
  - `--cycles N`：每个工位检测满 N 次自动停（测试用）；`--duration S`：运行 S 秒后停；都不写时持续运行，直到按 `Ctrl+C`（`SIGINT`）或者收到 `SIGTERM`。
  - 收到停止信号后打印 `stopping (press Ctrl+C again to force quit)`，等各工位停下、存图队列写完再退出；队列里还有图时打印 `writing N queued image(s)...`。这时再按一次 `Ctrl+C`（或者再发一次 `SIGTERM`）会立刻强制退出，没写完的图就不要了。
  - `--stats-interval S`：每隔 S 秒打印一次区间统计（默认 10，`0` 表示只在结束时打印全程统计），包含每工位的检测次数、PASS/FAIL/NONE/ERROR 计数、速率、丢帧、重连、存图与丢弃张数，以及 `flow_ms` 和 `latency_ms` 的 `p50`、`p95`、`max`。
  - 默认逐件打印一行（`[<工位>] #<序号> frame <帧号> <PASS|FAIL|NONE> flow <耗时> ms latency <延迟> ms`，流程出错时打印 `ERROR <消息>`）；`--quiet` 只打印统计、流程出错和相机连接变化。
  - 多相机工位的连接日志用 `[工位/相机名]`，统计多写 `missed=N`（没拍成的件数）。缺图日志每秒至多一条，写上这段时间的件数、本次缺的相机和超过窗口的时间差。两件最短间隔不到窗口两倍时提醒一次。这两种提醒在 `--quiet` 下也打印。
  - 打印由单独的线程负责，工位线程不等控制台。控制台写得慢或者被卡住时（例如 Windows 控制台开着“快速编辑模式”时选中了文字），最多排 1000 行，多出来的行丢掉，统计块末尾显示 `console lines dropped: N`；统计块和提示不会丢。
  - **异步存图**：所有工位共用一个后台写盘线程与有界队列（最多 64 张、合计 512 MiB，每张按 `stride × height` 计，哪个先到上限就丢弃并计数，不阻塞检测；队列为空时单张超过 512 MiB 也收下），停止时把队列中已入队的图写完再退出；存图文件按本地时间命名为 `<年月日>_<时分秒>_<毫秒>_<工位ID>_<序号>_<PASS|FAIL|NONE|ERROR>.png`，几台相机的工位在 `.png` 前面再加 `.<相机的 input>`（U16 自动存成 16 位 PNG，支持 UTF-8 中文目录）；`save_images.max_files > 0` 时按本工位统计，只计数并删除符合该命名规则且属于本工位的最旧 `.png`（多个工位共用同一存图目录时互不误删），不碰目录里别的文件。不带 OpenCV 编译时，工位配置了存图会在启动时报错退出。
  - 退出码：正常停止（`Ctrl+C`、`--cycles`、`--duration`）为 `0`，启动失败或参数错误为 `1`（运行中流程出错和相机断开只计数，不影响退出码）。示例工位文件见 `tests/data/cli/live_fake.json`。

### 图像延迟从哪里开始算

运行画面、记录详情和 `oi_cli live` 都以毫秒为单位。`flow_ms` 是流程自身的耗时。
`latency_ms` 从本件最早的图像时间戳算到流程返回，包括这段时间内的排队、等待其他相机以及流程内同步执行的输出节点（如 `io.modbus_tcp`）。
它不包括之后的总判定、服务向 PLC 回答触发结果、MES 上报、存档和界面刷新。出错的件不计入延迟统计。

| 图像来源 | 时间戳对应的时刻 |
| --- | --- |
| Aravis 直连 GigE 或 USB3 | 通常是接收图像头包时，包含之后的传图时间。取不到可用的系统时间戳时回退到本机当前时刻 |
| 厂商 GenTL 驱动 | 驱动通知整帧就绪后，先前的传图时间没有计入该帧延迟 |
| 测试相机 | 生成测试图之后，不能用来推算真实相机的采图时间 |

多相机工位逐帧取时间戳再取最小值，缺时间戳的帧用取到它时的本机时刻补齐。单相机没有时间戳时用 `flow_ms`。
例如某件触发后 45 ms 才收到 GenTL 整帧通知，又过 160 ms 流程才结束。界面显示 160 ms，但从触发到流程结束已经用了 205 ms。

### 阶段一关口怎么测

验证路线图阶段一关口（标准件上定位重复精度 ≤ 0.1 像素，按 1σ 算；节拍 ≤ 200 ms，算上采图和传图）的标准步骤：

1. 固定光照和相机，将标准件静置不动，连续拍摄 30 张以上图片存盘到同一目录。
2. 运行 `oi_cli bench <流程.json> <图片目录> --plugins <插件目录>`，查看位姿输出里 `x_px`、`y_px`（以及 `angle_deg`）的 `std`。关口按 1σ 算：`x_px`、`y_px` 两个 `std` 取较大的那个，不超过 0.1 像素。
3. 在目标工控机上使用 Release 版构建运行同一命令，查看 `timing` 段中 `total` 的 `p95` 和 `max`：这是流程本身的耗时，不含采图与传图，只是节拍的一部分。
4. 节拍：在目标工控机上接真实相机，使用 Release 版按产线的方式连续触发。由 PLC 或外部计时设备在同一时钟下记录每件的触发时刻和对应结果有效时刻。
   按工件号或触发序号配对，逐件相减，再统计 `p95` 和 `max`，对照 200 ms。缺图、超时和无结果单独计数，不用上一件的结果补齐。
   同时保留 `latency_ms` 排查瓶颈。只给它加曝光时间会漏掉 GenTL 通知前的传图等阶段；外部实测的总时间已含曝光，不再重复加。
5. 注意：`oi_cli bench` 测的是**重复精度**（同一标准件反复测量的离散程度），不是与真值相比的绝对精度。

## Python 算子（`apps/python_host/`、`python/openinspect/`）

用户用 Python 写的算子（任务 045）。写法见 [python-operators.md](python-operators.md)，为什么一个节点一个进程见
[ADR 0002](adr/0002-python-operators-in-separate-processes.md)。对流程来说它就是普通的算子：`PythonOperator` 实现 `IOperator`，
端口、参数从脚本里读来。`oi_cli` 和 `oi_station` 都链接 `oi::python_host`，核心和插件不知道有 Python。

**脚本目录**在工位（流程）文件旁边，叫 `python/`。`.py` 文件一个就是一个算子 `python.<文件名>`；点开头的是软件自己建的：

| 路径 | 内容 |
|---|---|
| `.work/<名字>/` | 脚本运行时的当前目录，Windows 上它只有这里能写 |
| `.log/<名字>.txt` | 脚本打印的东西和完整的报错，太长了去掉前面的；`_read` 是读声明时的，`_packages` 是装包的 |
| `.packages/<编号>/` | 另外装的包，见下 |

**进程**（`python_process.h`）：

- 流程加载时每个节点起一个，跑的是 `openinspect/worker.py`。标准输入输出上一行一条 JSON，写法在它的开头，两边要一起改。
  脚本自己打印的改道到日志，弄不乱消息。
- 脚本的内容由 C++ 发过去。运行到一半换了脚本，正在跑的进程崩了重起，用的还是原来那份。
- 图放在共享内存里（`shared_block.h`），由 C++ 建，不够大就换更大的。脚本看到的输入图直接指着它，只能读；它留着输入图没放时，下一张换
  一块新的，不会改掉它手里的。
- 脚本抛异常，这一件报错，进程留着；崩溃、超过 `timeout_ms`，结束进程，这一件报错，马上重起。`init()` 最多 60 秒。超时的时候由
  `worker.py` 里的另一个线程说出停在哪一行；电脑很忙、到时间还没说出来的，再等它最多 0.2 秒。
- 服务崩了它们也跟着结束，和训练程序一样，见“起停训练程序”。

**登记**（`python_library.h`）：启动时用一个单独的进程把全部脚本的声明读一遍，再 `Registry::replace()`。哪个让它崩了、卡住了，记下来，
换一个进程读剩下的。造好的实例不受影响。

**另外装的包**（`packages.h`、`openinspect/packages.py`）：用户传上来 `.whl`，不联网。

- 每改一次都把全部包重新装到 `.packages/<编号>/`，装好、查过不缺别的包，最后写 `packages.json`；编号最大、有这个文件的就是现在用的，
  所以断在哪一步都不会坏掉原来的。换下来的等没有进程用了再删。
- 不叫 pip 装，只用它带的 `packaging` 认文件名、系统、版本要求，解压自己做：pip 先装到临时目录再挪过去，Windows 上挪过去的文件带着临时
  目录的权限，低权限账号读不到。
- 装完重新登记全部脚本：原来缺包、读不成的，装好就能用了。

**Windows 上的账号**：服务是系统账号，脚本的进程换成 LocalService，再去掉多余的特权。它改不了程序、工位文件和别的脚本，读不到账号文件、
证书私钥和对接设置；`oi_cli` 不是系统账号，就用当前用户跑。不是沙箱：它能联网，能读普通文件。

**运行环境**：`cmake/OiPythonRuntime.cmake` 把 CPython、numpy、OpenCV 拼成 `bin/python/runtime/`，和训练环境是两份，互不影响。程序从自己旁边
找，没有就是没装“Python 算子”这个组件：脚本还在，算子用不了，界面写明原因。

## 检测服务和界面

产线上检测和界面分成两个进程（Max 2026-12-10 选的方案 A，见
[图形界面选型方案](https://claude.ai/artifact/3BnQToE5aNzGoiHn1DPaCB)）：

- **检测服务 `oi_station`**（任务 022）：没有界面的常驻程序。按工位文件连续检测，和 `oi_cli live` 用同一个
  `LiveRunner`；同时提供 HTTP 和 WebSocket 接口：开始和停止运行，推送每件的结果、相机事件、统计和预览图，
  读和替换工位文件、流程。
- **界面**（任务 023 起，见下面的“界面”一节）：React 写的网页，由服务当静态文件给出。工控机上先用系统自带的
  Edge 以应用模式打开，别的电脑直接用浏览器打开。界面只通过接口连服务，不加载插件，不碰相机。
- 界面卡住、关掉或者网断了，检测照常：工位线程只把结果放进有上限的队列，从不等界面；客户端收得慢时先丢预览图。
- 接口的契约在 [docs/api/service-api.md](api/service-api.md)（版本 1）。服务默认只监听本机 `127.0.0.1`；
  要让别的电脑连，用启动参数指定监听地址，而且必须配置账号文件：别的电脑要登录，权限分操作工（只看）、
  工程师（改工位文件和流程、开始和停止运行）和管理员，每个改动都写审计日志，同一个文件一次只让一个人改。
- 服务用到的 cpp-httplib、nlohmann/json 和 Monocypher 只链接进 `apps/oi_station`（nlohmann/json 还用在 `oi::ocr_font_file` 里），
  核心仍然不依赖第三方库。

## 检测服务 oi_station

`oi_station`（`apps/oi_station`，任务 022）按工位文件连续检测，同时按 [docs/api/service-api.md](api/service-api.md)
提供 HTTP 和 WebSocket 接口。工位文件的写法和 `oi_cli live` 一样（见“工位文件（格式版本 1、2）”），两个程序用同一个
`LiveRunner`。

运行记录保存在 `<数据目录>/records/records.db`，原图仍在各工位的存图目录。备份或搬走前先停服务，
让存图和记录线程写完队列，再一起复制 `records/` 和存图目录。记录里保存的是图片的绝对路径。
记录库打不开时检测照常运行，记录接口返回 503（`records_unavailable`），具体原因见服务日志。

**工件编号**（接口文档 3.15，`apps/oi_station/part_ids.h`）：外面在拍照前写进来，工位线程收到帧就取走，每个编号只用一次。
一帧用的是它到达之前（按 `Image::timestamp_ns`）最后写进来的编号，更早写的作废。这样检测比拍照慢、几帧在驱动里排队时
不会把后一件的编号配给前一件，丢了一帧也不会让后面的全错一位。开始运行时清空。外面没给、流程写了 `part_id_from` 时，
跑完流程以后取那个文字输出的第一行（`PartIds::fromText`）。编号跟着这一件进 `cycle` 消息和运行记录；
任务 029 以前的记录库打开时自动加上这一列，旧记录的编号是 `null`。

**推给 MES**（`apps/oi_station/mes_sender.h`，写法和消息格式见 [io-mes-http.md](io-mes-http.md)）：数据目录的
`integration.json` 里写了 `mes` 才开。`MesSender` 自己的线程从运行记录库里按编号一条条读，POST 出去，收下一条才发下一条，
位置记在同一个库的 `cursors` 表里。记录线程写完一批只通知它一声，工位线程和它没有关系，所以 MES 慢、停机都不影响检测，
重启以后从断的地方接着发。放在库里而不是另存一个文件：库坏了换成新的，位置跟着一起重来，不会错位。

**OPC UA 服务器**（`apps/oi_station/opcua_server.h`，变量和用法见 [io-opcua.md](io-opcua.md)）：`integration.json` 里写了
`opcua` 才开。用 open62541，它只在 `OpcUaServer` 自己的线程里跑：工位线程把一件的结果放进队列就走，这个线程每 10 毫秒取一次，
把一件的全部变量一起换掉，再去应答客户端，所以一次读请求读到的一定是同一件，客户端再多、再慢也不影响检测。登录用现有的
账号文件；默认不加密，只监听本机。加密（`opcua.security`）用库自带的 OpenSSL 安全策略，证书和信任名单归 `OpcUaSecurity`
（`opcua_security.h`）管，自己验客户端的证书，不用库的 PKI 目录。信任一个马上生效；取消信任要断开连着的，重开服务器。

**加密**（任务 039，接口文档 3.29、3.16）：网页、MES、OPC UA 共用 OpenSSL，只在 `OI_WITH_OPENSSL=ON` 时编进来，默认都不打开。

- `SecureWeb`（`apps/oi_station/secure_web.h`）在另一个端口上开 cpp-httplib 的 `SSLServer`，路由和 `http://` 的同一份，令牌、锁、推送都通用。
  关掉、换端口时，旧的监听等发出的应答写完再停，所以能从加密的页面上关掉加密。端口被占用时每 5 秒再试。
- 换证书不重开监听：每次握手时取当时的证书，连着的不断。只收加密的时候，`http://` 只认从本机来的连接；设置文件坏了也按只收加密的算，
  不会因为文件坏了就退回明文。
- 发给 MES 的 `https://` 用 `makeTlsClient`（`tls_client.h`）：Windows 上用系统的证书库检查，别的平台用系统的 CA 文件；指定了证书就只认它。
- 用到 OpenSSL 的只有 `tls_certificate.cpp`、`tls_client.cpp`、`secure_web.cpp` 和 open62541 的加密部分，头文件不露出它的类型；不带 OpenSSL 时
  编另一半，返回“这个版本不带加密”。

**改对接设置**（接口文档 3.16，`apps/oi_station/integration.h`）：管理员从接口存新的 `integration.json`，`Integration` 停掉改到的那
一样，再按新设置开一个，检测照常运行。运行中的事和写好的记录都先到 `Integration`，它拿着锁取一下现在开着的是哪个，再在锁外
转过去，所以换的时候工位线程不用等。MES 的位置在库里，换了接着发；OPC UA 服务器先接上运行中的事，再拿这次运行的统计当起点，
按件的序号去掉重复的，计数和 `GET /api/v1/run` 对得上。口令只进不出：读的接口把请求头的值换成 `null`，存的时候 `null` 表示
沿用磁盘上的。

```sh
./build/dev/bin/oi_station station.json --plugins build/dev/bin/plugins
# 浏览器打开 http://127.0.0.1:8640/api/v1/info 能看到服务信息和版本
```

| 启动参数 | 说明 |
|---|---|
| `<工位文件>`、`--plugins <目录>` | 必填。工位文件格式不对时打印警告，照样启动，可以从接口换成改好的（接口文档 3.4） |
| `--listen <地址>` | 监听的地址，默认 `127.0.0.1`，只有本机能连。别的地址（例如 `0.0.0.0`）让别的电脑连，这时必须给 `--users`，而且账号文件里至少有一个账号 |
| `--port <端口>` | 默认 8640；`0` 由系统挑一个空闲端口，启动时打印出来 |
| `--users <账号文件>` | 登录用的账号文件，见下文 |
| `--data-dir <目录>` | 数据目录，默认是工位文件旁边的 `oi_station_data`，见下文 |
| `--training-tools <目录>` | 训练工具目录：`oi_tools/` 和 `uv`，见下文“训练环境和数据集”。不给时这台电脑不能装训练环境 |
| `--ui-dir <目录>` | 界面目录（`index.html` 和它用到的文件）。不在 `/api/` 下的路径从这里给文件，不用登录；文件不在、路径最后一段没有扩展名时给 `index.html`（接口文档 3.9）。不给时这些路径都返回 404 |
| `--allow-host <主机名>` | 另外允许的 `Host` 头主机名，例如用工控机的计算机名打开页面时（默认只认 IP 地址和 `localhost`，挡 DNS 重绑定），可以写多次 |
| `--allow-origin <来源>` | 另外允许连 WebSocket 的页面来源，例如开发时跑在别的端口上的界面 `http://localhost:5173`，可以写多次 |
| `--keep-frames <帧数>` | 每个工位留着最近几帧给界面放大看原图（接口文档 3.8），默认 4，0~64。留着的帧占内存；相机驱动直接交出自己的缓冲区（不是拷贝出来）时，相机的 `buffer_count` 要比它大 |
| `--log-file <路径>` | 日志写进这个文件（UTF-8 路径，每行开头带精确到毫秒的本地时间），超过 10 MiB 改名轮转（`oi_station.log` → `oi_station.1.log` → …），最多留 10 个文件；不给时照旧写标准错误和标准输出 |
| `--auto-start` | 服务启动以后马上开始运行；显卡加速开着却还找不到显卡时（刚开机，驱动没准备好）最多先等 30 秒，等不到就用 CPU；开始失败时服务照常运行，改好以后可以从接口再开始 |
| `--check` | 启动以后自己按 HTTP 请求一次服务信息，打印出来就停止，不开始运行。给测试（`oi_station_check`）和装好以后的检查用 |
| `--service` | Windows 服务模式（由 Windows 服务管理器启动，`StartServiceCtrlDispatcherW`）。收到停止或关机通知时与 `Ctrl+C` 一样先停止运行、写完存图队列再退出；启动失败时返回非 0 服务退出码触发自动重启。非 Windows 平台报错退出 |
| `--install-service` | 在 Windows 上用 `CreateServiceW` 注册（或更新已有）同名服务（默认 `OpenInspect`，显示名“OpenInspect 检测服务”，自动启动、LocalSystem、失败 5s/5s/60s 自动重启、一天清零计数），其余启动参数原样写进服务命令行并在末尾加上 `--service`；需要管理员权限 |
| `--uninstall-service` | 在 Windows 上停止（若正在运行）并删除服务；需要管理员权限 |
| `--service-name <名字>` | 配合 `--service`、`--install-service`、`--uninstall-service` 指定 Windows 服务名，默认 `OpenInspect` |

- `Ctrl+C` 或 `SIGTERM` 停止：先停止运行（等工位停下、存图队列写完），再退出；再按一次 `Ctrl+C` 强制退出。
- 退出码：0 正常停止（`--check` 时是检查通过），1 参数错误、启动失败或者检查没通过。启动失败的情况：工位文件、界面
  目录不在，账号文件读不了，监听别的地址却没有账号，端口被占用（同一个端口只能有一个 `oi_station`），写不了审计日志。
- Windows 上命令行参数按 UTF-8 传入（`apps/oi_station/oi_station.manifest`），和 `oi_cli` 一样。
- 版本 1 在局域网上是明文 HTTP（接口文档第 7 节），工控机连产线设备的网口最好和办公网分开。

让别的电脑连（例如产线上另一台电脑用浏览器打开 `http://LINE1-PC:8640/`）：

```sh
oi_station --users D:/line1/openinspect.users --add-user zhang --role engineer
oi_station D:/line1/station.json --plugins plugins --ui-dir ui --listen 0.0.0.0 \
    --users D:/line1/openinspect.users --allow-host LINE1-PC
```

**账号文件**（接口文档第 2 节）：第一个管理员由安装程序或命令行加，之后管理员从接口加、改、删（3.26，界面的“账号”页），
每个人从接口改自己的密码。命令行一直能用，例如管理员忘了密码的时候：

- `oi_station --users <账号文件> --add-user <名字> --role <角色>` 加账号，文件不在时新建；`--set-password <名字>` 改密码，
  `--set-role <名字> --role <角色>` 改角色，`--remove-user <名字>` 删账号，`--list-users` 列出名字和角色。
- 密码从标准输入读，至少 8 个字符；在终端里输入时不回显，要输两遍。文件里只存 Argon2id 哈希。
- 角色：`viewer`（操作工，只看）、`engineer`（工程师，另外能开始和停止运行、改工位文件和流程、看审计日志）、`admin`
  （管理员，另外能管账号、改对接设置、解开别人的锁）。本机来的请求不登录时按 `viewer`，要改东西也得先登录。
- 服务每次有人登录时检查账号文件改过没有，改过就重新读，所以用命令行改账号不用重启服务；删掉的账号、改了角色或密码
  的账号，已经发出的令牌立即作废，用它连着的 OPC UA 客户端也不能再读写。
- 服务和命令行都是读最新的文件、改一处、马上改名替换，两边交替改谁的都不丢；没有跨进程的锁，只有同一瞬间一起存才会
  丢掉先存的那个。文件坏了、读不了时不会拿新的盖掉它。
- 文件只给系统、管理员和写它的账号读写（Windows 上不跟着目录的权限走，macOS、Linux 上是 0600）。

**数据目录**（`--data-dir`，默认工位文件旁边的 `oi_station_data`；用命令行管账号时默认在账号文件旁边）：

- `audit.jsonl`：审计日志，一行一条 JSON。记服务启动和退出、登录（成功的和名字或密码不对的）、退出登录、开始和停止
  运行、替换工位文件和流程、新建流程文件、改对接设置、管理员解开别人的锁、改账号；不写密码、令牌和文件内容。超过 10 MiB 时改名为
  `audit-<年月日>_<时分秒>.jsonl`，另起一个新文件，旧的不自动删。工程师可以用 `GET /api/v1/audit` 从新到旧查。
- `backups/`：每次替换工位文件、流程之前的旧文件，名字是 `<年月日>_<时分秒>_<毫秒>_station.json` 和
  `<年月日>_<时分秒>_<毫秒>_flow_<工位 ID>.json`（同一毫秒重名时再加 `_2`、`_3`），不自动删。新建流程文件
  （接口文档 3.5 的 `If-None-Match: *`）没有旧文件，不备份。改对接设置前的旧文件是
  `<年月日>_<时分秒>_<毫秒>_integration.json`。
- `integration.json`：OPC UA 和 MES 对接的设置，从接口改马上生效，自己手写的在服务启动时读（见上面“改对接设置”）。里面有 MES 的
  口令，所以服务写它和它的备份时，只给系统、管理员和运行服务的账号读写，不跟着数据目录的权限走。
- `https.json`、`https/`、`opcua/`：网页加密的设置，网页的证书和私钥，OPC UA 服务器的证书、私钥和信任的客户端。没打开过加密就没有。权限和
  `integration.json` 一样，不备份；拷到另一台电脑上用之前先删掉，两台不要用同一把私钥。
- `uploads/`：正在传、传完还没用的大文件（接口文档 3.17，例如要导入的 `model.onnx`）。用掉就挪走，24 小时没用的
  自动删，服务每次启动时清空。
- 写不了审计日志时服务不启动：之后的登录和改动都记不下来。

**模型库**（接口文档 3.18，`/api/v1/models`）：工位文件旁边的 `models/` 目录，一个模型一个子目录。

- 每次都现看磁盘，不另外记账：直接把导出的模型目录拷进去，界面里就能看到。缺文件、`model.json` 不合格式的也列出来，
  写明原因。
- 导入时先检查 `model.json`，再把传上来的文件挪进 `models/.tmp-<n>/`，最后改名成模型的名字；删除时先改名成
  `.tmp-<n>/` 再删。所以别的程序看到的都是完整的模型；做到一半断电留下的目录，下次启动时清掉。
- 还有工位保存着的流程在用的模型不能删。只看流程里以 `_path` 结尾的参数，没保存的流程不算。

**字模库**（接口文档 3.28，`/api/v1/fonts`）：工位文件旁边的 `fonts/` 目录，一种字体一个 `<名>.json`，`read.ocr_font` 用。

- 和模型库一样每次现看磁盘，直接拷进去的也认。写之前用算子读文件的同一份代码（`oi/ocr_font_file.h`）检查，存得进去的算子就读得了。
- 整个文件一起换，先备份再改名替换；靠版本号挡住两个人同时改，不用锁定。
- 存了以后放掉试跑留着的流程，下次试跑就用新的字模；正在运行的流程不受影响，下次开始运行才换。

**运行中改参数**（任务 041，接口文档 3.30，`PUT /api/v1/stations/{id}/flow/params`）：工程师在不停止运行的情况下只改流程里几个参数的值（例如判定上下限、置信度阈值），下一件开始生效，同时存进流程文件。

- 必须先锁定该流程并带 `If-Match`，按接口文档顺序依次查正在停止、锁、版本、改动项、`needs_stop` 和 `flow_file_changed`。标了 `needs_stop`（例如模型路径、设备、精度）以及有外部副作用（`side_effects`，例如写 PLC）的算子参数不能在运行中改。
- 运行中换流程分成两步：先在锁外按新原文加载每个共用该流程文件的正在运行工位（传入正在跑的流程作为 `previous`，没改参数的节点直接复用，深度学习算子在模型/后端/设备/精度不变时共用已加载的模型），全部加载通过且输入匹配后，先备份并落盘新文件，再逐个通过 `LiveRunner::swapFlow` 在两件之间切换（正在做的那一件用旧参数做完，从返回的 `from_seq` 起用新参数，旧流程在接口线程的 `plugin_mutex` 内释放）。任何一步失败时，正在跑的流程和文件都不变。
- 改完写审计日志 `flow.params`（文字值超 200 字节按 UTF-8 边界截断）并推带 `applied` 的 `config_changed`；值与文件完全相同时什么都不做（不备份、不写文件、不写审计）。没在运行时同样可用，落盘后下次开始运行生效（`applied` 为空）。

**试跑**（接口文档 3.11，`POST /api/v1/stations/{id}/flow/try`）：工程师改流程时用工位留着的一帧或一张样图把流程跑
一次，看每个节点的输出。

- 只在停止运行时试跑，同一时间只跑一个；开始运行要等正在跑的试跑跑完。不改文件，不用锁定，不写审计日志。
- 算子声明了 `side_effects` 的节点（例如 `io.modbus_tcp`），以及直接、间接用到它们输出的节点，先从流程里去掉，
  不创建、不调 `init()`、不运行，返回里是 `skipped`。去掉了节点时，加载出错的 `message` 里的行号列号是去掉以后重新
  写出的文本里的，可能和保存的文件对不上；界面按 `error.node` 标出节点。
- 服务留着最近一次试跑加载好的流程（同一个工位、同样的原文时直接用，带模型的流程不用再等），所以带模型时内存里
  会多一份模型；开始运行和服务退出时放掉。

**样图**（接口文档 3.12，`/api/v1/samples`）：工程师从自己电脑上传来试跑的图片，只放在内存里。

- 按文件内容认格式（`apps/oi_station/image_decode.h`）：PGM、PPM 都用 `oi_cli` 读 PGM、PPM 的代码，带不带 OpenCV
  结果一样；PNG、JPEG、BMP 要带 OpenCV 编译。先按文件头算出解码要多大内存，超过 256 MiB 的不解码。
- 同一时间只解码一张，解码时内存里多出一张图；放不下时（16 张，像素一共 1 GiB）丢掉最早传的，正在用它试跑的照样
  跑完。上传、删除不写审计日志，服务重启就没了。
- 请求正文的上限按资源先查 `Content-Length`：上传样图 64 MiB，别的 8 MiB，超过的不收正文就返回 413。分块传输
  （`Transfer-Encoding`）的正文不收，返回 411：收下来才知道有多大。浏览器发的请求都带 `Content-Length`。

**显卡加速**（接口文档 3.25，`acceleration.h`、`acceleration_check.h`，任务 033）：

- 服务从插件目录里找 `infer.tensorrt` 导出的两个函数，找不到就是 `unavailable`，界面不显示这一块。
- 运行库是用户传上来的 NVIDIA 的 wheel。它要加载进服务自己的进程，所以只收 SHA256 和代码里写死的一样的，只取出两个动态库和许可证，
  放在数据目录的 `acceleration/<版本>/`。重装时换一个目录（`<版本>-2`……）：Windows 上加载过的动态库在服务退出以前删不掉，旧目录下次启动时再清。
- 设置记在 `acceleration.json`：开没开、谁装的、每个文件的 SHA256、上次检查通过时的显卡、驱动和运行库版本。开着时，服务启动会把文件
  重新核对一遍，对不上就是 `broken`，不加载。
- 显卡由 `nvidia-smi` 查。每次开始运行以前再看一眼，显卡不见了就改用 CPU，设置不变，好了自动恢复。
- 显卡检查在单独的线程里跑，和检测运行、试跑、批量重跑、训练、开关互斥，标注助手给它让路。检查单独用一个编译缓存目录，这样“第一次
  编译要多久”是真的；通过了把编译结果留下来给运行用，没通过就删掉。
- 比较结果的规则在 `result_compare.h`：类别一样、框的位置和分数最接近的配成一对。分数离阈值 0.01 以内的不算：可能一边刚好够、另一边
  刚好不够。
- 检查结果存在 `acceleration_check.json`，里面没有图片。界面上能下载成一个文件。
- 编译好的模型在数据目录的 `cache/tensorrt/`，删运行库时一起删。

**起停训练程序**（`apps/python_host/child_process.h`，和 Python 算子共用，任务 030）：训练是单独的 Python 进程，服务里不嵌 Python。

- 直接起程序，不经过命令行解释器。标准输出一行一条消息交给服务；标准错误直接写进日志文件，不经过服务；标准输入用来发
  “提前结束”，也告诉它服务还在。
- 只给它这三个文件，服务的端口和别的文件都不给，不然服务重启时端口还被它占着。
- 取消时它和它开的读图进程一起结束：Windows 上都在一个作业对象里，macOS、Linux 上在一个进程组里。
- 服务崩溃时：Windows 上系统关掉作业对象，里面的进程全部结束；macOS、Linux 上训练程序看到标准输入断了自己退出。

**训练环境和数据集**（接口文档 3.19、3.20，`training_service.h`、`dataset_store.h`）：

- 安装时勾了“模型训练”的电脑，服务带 `--training-tools <目录>` 启动，目录里是 `oi_tools/` 和 `uv`；没有它就装不了训练环境
  （工控机）。训练程序从这个目录运行，不装进环境，所以软件升级以后，只要包清单没变就不用重装。
- 要装哪些包写死在 `oi_tools/training_packages.json`：每个包的版本、文件、大小和 SHA256。环境照哪一版清单装的记在数据目录的
  `training.json`，和现在带的对不上就是 `outdated`。那里还记着训练目录、用哪个 Python、下载来源、代理、查到的包版本和显卡，
  每次都现看，装好以后不用重启服务。
- 安装也是一个任务（`training_setup.h`、`oi_tools/training_env.py`）：`uv` 先下载 Python，再用它运行训练程序，下载全部的包、核对、
  装好，最后真的训练一次很小的。没下完的下次接着下；只有装包那一小段会动原来的环境，断在这时下次从头装，不用重新下载。
- 训练目录默认在数据目录里。放到别的盘时，Windows 上只能直接放在 NTFS 盘的根目录下，由服务新建，只有系统、管理员和运行服务的账号
  能写：服务用系统账号运行里面的程序，别人能改它就等于拿到了系统权限。
- 数据集在训练目录的 `datasets/<名字>/`：`dataset.json` 是种类，`files/` 是传上来的图片和标注，原样放着，`check.json` 是检查的
  结果，`coco/` 是检查通过后写的统一格式。检查由训练程序做，服务只存结果。在界面里标过的另有 `original-labels/` 和
  `suggestions.json`，见下面的“标注”。
- 检查结果里记着检查时 `files/` 有几个文件、一共多大、最新的修改时间，对不上就回到“还没检查”。所以直接往目录里拷文件
  也看得出来。
- 新建、删除和模型库一样靠改名（`named_dirs.h`）。放文件时先写在旁边再改名，不会留下半张图；为了快，不逐个等落盘，
  断电后可能要重传，检查时会查出打不开的图。

**训练任务**（接口文档 3.22，`training_jobs.h`）：检查数据集、下载权重、转换、训练都是一个任务起一个训练程序，同一时间只跑
一个。

- 训练目录的 `jobs/<编号>/` 存任务对象、给训练程序的任务文件、每轮的结果和日志，留最近 100 个。训练程序把文件写进这里的
  `out/`，做完由服务收走（例如放进模型库）再删掉；收不走时（磁盘满了等）留着，任务的错误里写着在哪。
- 训练程序在标准输出上一行一条 JSON 报进度、每轮的结果、最后的结果或者出错的原因，格式写在 `training_jobs.h` 开头。不认识的行
  跳过，别的库往标准输出写东西也不影响。没说原因就退出的算崩溃，看日志。
- 提前结束是往它的标准输入写一行 `stop`，它跑完这一轮就用目前最好的一轮出模型；取消是直接结束它和它开的进程。
- 进度最多每秒推一次；任务对象只在状态变了时写盘。服务退出时取消正在跑的任务，记成 `interrupted`；服务崩溃、断电的，下次启动时
  补记。

**权重和开始任务**（接口文档 3.21、3.22，`training_weights.h`、`training_requests.h`）：

- 能用的公开权重写死在 `training_weights.cpp`：地址、文件名、校验值、能不能交付。RF-DETR 检测、分割起步用的 DINOv2 的版本和 SHA256 同
  `python/oi_tools/rfdetr_init.py`；D-FINE 检测起步用的 `d-fine-nano-coco`、`d-fine-small-coco`（`use: "init"`、`tasks: ["detect"]`、按尺寸对应）的版本和 SHA256 同 `python/oi_tools/train_dfine.py` 的 `COCO_WEIGHTS`；缺陷检测的编码器是 timm 发布的带寄存器的 DINOv2，small、base、large 各一个文件，`patchcore-small` 与
  Dinomaly `small` 共用 `dinov2-reg-small`（`anomalyWeights("patchcore-small")` 映射到它）；RF-DETR 官方权重照 rfdetr 自带的清单，
  升级 rfdetr 时一起核对。下好的放在训练目录的 `weights/`，由训练程序核对校验值，对了服务才挪过去，所以文件在就能用。
- 检测尺寸分训练（`detectVariants()`，含 `d-fine-nano`、`d-fine-small`）与转换（`convertDetectVariants()`，仅 RF-DETR，D-FINE 不能转换）；
  训练请求核对初始权重与尺寸匹配（RF-DETR 用 `dinov2-small`，D-FINE 用对应尺寸的 COCO 权重），接着训练按 `modelArchitecture(task, variant)` 核对已有模型的 `architecture`。
- 接口只收名字和编号：路径由服务拼好写进任务文件，请求里带不进路径和命令行。
- 检测与分割训练在 `worker.py` 的 `_train_detection` 按 `variant` 是否以 `d-fine-` 开头分发到 `oi_tools/train_dfine.py` 或 `oi_tools/train_rfdetr.py`（共用参数转换和数据划分）；缺陷检测训练在 `_train_anomaly` 按 `variant` 分发：`patchcore-small` 调 `oi_tools/train_patchcore.py`（选项只有 `size`、
  `batch_size`、`seed`、`device`，不收 `max_steps`、`val_ratio`，没有训练曲线），其余（`small`、`base`、`large`）调 `oi_tools/train_dinomaly.py`
  （按步数算，没有轮和准确度曲线）。两者都不能提前结束、不能接着以前的模型训练，编码器权重都从 `weights/` 里的文件读，训练时不联网：
  anomalib 自己会叫 timm 去下载，所以建模型时把 timm 的地址换成本地文件。
- 训练、转换和检测运行互斥：开始任务和开始运行都拿着 `edit_mutex` 查对方。检查数据集和下载在运行时也能跑，用低优先级。
- 模型做好以后和导入走同一个函数。训练的时候名字被别人占了就在后面加 `-2`、`-3`，不会白训练。

**标注**（任务 032，接口文档 3.23，`label_document.h`、`label_store.h`、`label_suggestions.h`）：

- 界面里标的只存一份：数据集的 `files/annotations.json`，COCO 格式，只写标过的图，没标的不会被当成良品。检查和训练读的就是它，不用
  转换。`info.format` 是 `openinspect.labels` 的才算在界面里标过。
- 传上来的标注第一次在界面里改时转成这一份，原来的标注文件挪到 `original-labels/`。之后只能再传图片，不能再传标注，免得两份打架。
- 每张图的标注、类别各有版本（内容的摘要）。存的时候带着读到的版本，对不上就是别人先改过，不会悄悄盖掉。每次都整份写到旁边再换上，
  断电不会留下半份。
- 自动标出来、人还没确认的放在 `suggestions.json`，不在 `files/` 里，所以检查和训练都看不到。人存过一次就算确认，从里面去掉。

**调曝光**（任务 042，接口文档 3.31，`camera_tuner.h`）：

- `CameraTuner` 停着的时候打开工位的一台相机：和开始运行一样按顺序设 `features`，记下曝光、增益和触发现在的值，设成软件触发，
  然后一次一次地拍。只改相机里的值，不碰工位文件；放开时改回记下的值。同一时间整个服务只调一台。
- 触发按选择器记：软件触发会动 `AcquisitionStart`、`FrameBurstStart`、`FrameStart` 三个的 `TriggerMode`，都要改回去，不然接线触发的
  相机换到厂商软件里就不对了。
- 相机的事都在一个锁里做，拍的时候也拿着。要放开的（关掉、开始运行、服务退出）先把 `interrupts_` 加一，等图的循环每 20 毫秒
  看一次，所以曝光再长也不用等拍完。
- 打开时拿着 `edit_mutex`，和开始运行不会撞上；开始运行时先放开相机。网页关掉不会来说一声，所以 30 秒没有请求就由扫过期锁的那个
  线程放开。
- 相机断开时改不回原值，直接关掉；重新上电以后相机用的是它自己存的值，开始运行时再按工位文件设。

**标注助手**（任务 032，接口文档 3.24，`annotation_assistant.h`、`oi_tools/annotator.py`）：

- 用 Meta 的 SAM 2.1（Apache-2.0）和 SAM 3（SAM License），代码是 transformers 里的（Apache-2.0），训练环境里本来就有。SAM 3 按许可证规则
  只能用在标注工具里：产线流程、插件、安装包里都没有它，权重由用户自己向 Meta 申请、导入。
- 助手是单独的进程，装着训练环境的 Python 跑 `oi_tools.annotator`，和服务用标准输入输出一行一条 JSON 说话。大家共用一个，一次
  做一件：点选、找相同排在“先算好一张图”前面，还没轮到的“先算好”被后来的顶掉；最多 8 个请求排队，一个最多等 2 分钟。
- 看一张图要先编码，慢（没有显卡时 SAM 2.1 tiny 约 1.3 秒，SAM 3 约 21 秒），编码完每点一下不到 0.1 秒，所以进程里留着最近
  几张编码好的。放大以后只编码屏幕上那一块：模型出的掩膜只有 256 或 288 格，看的地方越小轮廓越细。
- 训练、转换、装环境、自动标、检测开始时服务先关掉助手，等它放掉显存；它们在跑时不给开。10 分钟没人用自己退出。
- 一批图自动标是一个训练任务（`oi_tools/prelabel.py`），只有 SAM 3 会：每个类别按一个英文词找，两个类别找到同一个东西时留更像的。

## 界面（`ui/`）

React + TypeScript 写的网页（任务 023 起），用 Vite 编译成 `ui/dist/`，由 `oi_station --ui-dir ui/dist` 当静态文件
给出，只通过接口（[docs/api/service-api.md](api/service-api.md)）连服务。随产品发布的只有 `ui/dist/`；
里面的 `licenses.txt` 是编译时生成的、打包进界面的第三方包（React、React Flow 等）的许可证和版权声明，
浏览器打开 `/licenses.txt` 就能看。

| 路径 | 内容 |
|---|---|
| `ui/src/api/` | HTTP 接口、出错的格式和中文说明（`errors.ts`）、登录令牌（`client.ts`）。帧和样图的图是二进制（接口文档第 5 节），取来用 `live/oiim.ts` 解开 |
| `ui/src/live/` | 实时连接：Web Worker（`liveWorker.ts`）里连 WebSocket、断线重连、把二进制图像解码成 `ImageBitmap`；`runState.ts` 按推送更新运行状态；`stationLive.ts`、`previewStore.ts` 攒着每个工位最近一件的结果和预览图，每一帧画一次；`overlay.ts` 把流程输出画在预览图上；`subscription.ts` 算订阅 |
| `ui/src/components/` | 顶栏、登录、服务信息、运行画面（`RunView.tsx` 排格子，`StationTile.tsx` 一个工位，`LiveParamsDrawer.tsx` 运行中右侧“调参数”栏）、流程页（`FlowView.tsx` 选工位、读流程，`FlowEditor.tsx` 编辑按钮、锁和撤销记录，`FlowCanvas.tsx` 用 React Flow 画、在画布上改，`OperatorPalette.tsx` 算子列表，`ParamPanel.tsx` 参数面板，`ParamRow.tsx` 流程页与调参数栏共用的单行参数输入，`TryPanel.tsx` 试跑面板，`TryImageView.tsx` 试跑的图和画在上面的结果，`TryZoom.tsx` 铺满窗口放大看，`TryOutputs.tsx` 选中节点的试跑输出，`CameraDialog.tsx` 选相机，`CaptureDialog.tsx` 选拍照方式，`ExposureDialog.tsx` 调曝光）、模型页（`ModelsPage.tsx` 外壳，`ModelsView.tsx` 模型库的列表和详情，`ImportModelDialog.tsx` 导入，`FontsView.tsx` 字模库，`ImportFontDialog.tsx` 导入字模，`TrainingBar.tsx` 训练任务的进度条，`JobLog.tsx` 任务的日志，`TrainView.tsx` 训练记录和详情，`TrainDialog.tsx` 开始训练，`TrainingCurve.tsx` 训练曲线，`DatasetsView.tsx` 数据集，`AddDatasetDialog.tsx` 选文件夹上传，`PrelabelDialog.tsx` 自动标，`AnnotatePage.tsx` 标注页（`AnnotateCanvas.tsx` 中间的图，`AnnotateImages.tsx` 图片列表，`AnnotateClasses.tsx` 类别，`AssistantPanel.tsx`、`AssistBar.tsx` 标注助手），`WeightsView.tsx` 权重，`ConvertDialog.tsx` 转换，`EnvironmentView.tsx` 训练环境，`SetupDialog.tsx` 装训练环境）、对接页（`IntegrationView.tsx`，OPC UA、MES 和 PLC 触发拍照的状态和设置，`WebEncryption.tsx` 网页加密，`WebCertificateDialogs.tsx` 生成、导入网页的证书，`MesCertificateDialog.tsx` 看 MES 的证书，`OpcUaTrustDialog.tsx` OPC UA 的证书和信任的客户端）、账号页（`AccountsView.tsx` 改自己的密码、管别人的账号，`AccountDialogs.tsx` 它的对话框）、确认框（`ConfirmDialog.tsx`）、要填东西的对话框的外壳（`ModalDialog.tsx`） |
| `ui/src/outputs.ts`、`ui/src/layout.ts`、`ui/src/deviceSize.ts` | 图旁边列哪些输出；格子怎么排；画布的分辨率跟着框的实际像素走 |
| `ui/src/flow/` | 流程图：读流程文件（`flowFile.ts`），和注册表合成节点、端口和连线（`graph.ts`），没写位置的节点自动排（`layout.ts`），端口类型的颜色和中文名（`portTypes.ts`），改流程的操作（`edit.ts`），撤销和重做（`history.ts`），参数的值和问题（`params.ts`），保存前的检查（`check.ts`），输入跟着工位的相机改（`matchCameras.ts`），保存出错的说明（`saveErrors.ts`），运行中调参数的纯函数和出错说明（`liveParams.ts`、`liveParamErrors.ts`），试跑结果和样图上传的说明（`tryRun.ts`） |
| `ui/src/models.ts`、`ui/src/modelList.ts` | 模型库：选来导入的文件哪个是哪个、名字能不能用、训练报告里要显示的；列表在 `models_changed`、`config_changed`、重新连上时重新读 |
| `ui/src/training.ts`、`ui/src/trainingJob.ts` | 训练任务：叫什么、做到哪、出错怎么说；最近一个任务，靠 `training_job` 推送更新 |
| `ui/src/datasets.ts`、`ui/src/datasetUpload.ts` | 数据集：选的文件夹里哪些要传、检查出的问题怎么说；几个文件一起传，断了接着传 |
| `ui/src/annotate/` | 标注页的逻辑：缩放和坐标（`view.ts`），改框和轮廓（`shapes.ts`），画到画布上（`drawLabels.ts`），读图和提前取下一张（`imageSource.ts`），自动存和别人先改过怎么办（`labelSaver.ts`），图片列表（`imageList.ts`），标注助手（`assist.ts` 和 `use*.ts`） |
| `ui/src/captureMode.ts` | 拍照方式（连续出图、定时拍照、接线触发、等信号拍照）和工位文件里相机的参数互相换，配对窗口填多少合适 |
| `ui/src/cameraChoice.ts`、`ui/src/stationCamera.ts`、`ui/src/stationFileSave.ts` | 给工位配相机：认出是不是同一台、改工位文件（换、加、删、改名）；取工位文件里的相机；锁上、存、解开工位文件和没存上怎么说 |
| `ui/src/exposure.ts`、`ui/src/tuneLoop.ts` | 调曝光：滑块和值互相换算、写进工位文件、出错怎么说；打开相机、改值、拍一张来回的那一圈 |
| `ui/src/integration.ts`、`ui/src/integrationForm.ts`、`ui/src/useIntegration.ts` | 对接：状态怎么说；对接页的表单和 `integration.json` 互相换、保存前的检查（和服务的一样）；每 2 秒读一次状态 |
| `ui/src/https.ts`、`ui/src/useHttps.ts`、`ui/src/certificates.ts` | 网页加密：状态怎么说，存了以后页面要不要换地址；证书文件的 PEM、DER 互相换 |
| `ui/src/accounts.ts` | 账号：角色能做什么，名字和新密码存之前的检查（和服务的一样） |
| `ui/tests/unit/` | 单元测试，Playwright 跑，不开浏览器 |
| `ui/tests/e2e/` | 端到端测试：在临时目录里写工位文件、建账号，起 `build/dev` 里的 `oi_station`（插件目录 `bin/test_plugins`），用 Chromium 打开 `ui/dist`。`flowStation.spec.ts` 在真服务上从头走一遍改流程：测试相机先跑几件留下帧，改参数、试跑、保存，查磁盘上的流程文件和备份，上传样图试跑，再开始运行。真服务做不出来的画面（各种几何输出的叠加、指定的判定和计数、大量预览图、各种流程图、指定的试跑结果）用 `fakeStation.ts`：假的服务，只给界面用到的接口，WebSocket 上发什么由测试定；`parts.ts` 画合成的零件图 |

- 登录：本机来的不登录按操作工看，点顶栏的“登录”换成工程师；别的电脑来的（`GET /api/v1/info` 的 `login_required`）
  先登录。令牌放在 `sessionStorage`：刷新页面不用重新登录，每个标签页各是一次登录。服务说令牌过期或者不认识
  （HTTP 401，或者 WebSocket 关闭码 4401，比如服务重启过、账号改了）时清掉令牌、提示重新登录，按没登录接着看；流程页有没保存
  的改动时不重建流程页也不切到登录页，改动只读留着并弹出登录框，期间停发试跑、保存和续期请求，用同一账号重新登录后
  按丢锁处理（重新锁上接着改、保存），换账号或取消登录先确认“丢掉改动”。对接页也这样，只是没有锁。
- WebSocket 和图像解码都在 Worker 里，页面的主线程只管画。断线自动重连，等 1 秒起、每次加倍、最多 10 秒。
  断开期间整页盖一层“和检测服务断开，正在重连”，最后的画面不清空。
- 运行画面每个工位一格，列数取工位数的平方根向上取整（1、2、2×2、3×2、3×3……），整屏放下不滚动。
  每件的结果（`cycle`）和预览图来得快，不放进 React 的状态：先攒着，每个工位只留最新的一份，浏览器下一次画
  页面时才更新，一帧最多一次；画不过来时中间的直接扔掉，不排队，画面不会越来越落后。
- 预览图的订阅：长边按格子里画布的实际像素（设备像素）往上取整到 64，本机最多 1024、每秒 10 张，别的电脑
  最多 640、每秒 4 张；不在运行画面、页面切到后台或者窗口最小化时不要预览图，工控机上不白白解码。
- 结果叠加：预览图上画同一 `seq` 的结果（每个工位留最近 16 件的结果等图来）。`Pose2D` 画十字，朝向那边的线长；
  `Detection` 画框，上边写类别和置信度（读码、读文字的写读到的内容，最多 32 个字；读文字分出来的单个字只画框）；带轮廓（`contours`）时不画框，改画轮廓线和半透明的填充，按奇偶规则填，
  孔是空的，文字写在轮廓最高点的上方；`Region` 画矩形、旋转矩形、多边形；`Line2D` 画线段；`Circle2D` 画圆；
  掩膜和热力图版本 1 没有像素，不画。原点在第一个像素中心，画布从图像边界起算，坐标先加 0.5 再按宽高分别缩放。
  半径等长度只缩放。完全移出画布的检测框不留贴边标签。线宽按屏幕像素固定为 2，外面
  再描一圈深色的边，亮图暗图上都看得清。一件最多画 500 个形状。
- 运行中调参数（任务 041，接口文档 3.30，`LiveParamsDrawer.tsx`）：运行画面每个工位表头给工程师和管理员一个“调参数”按钮，点开后在运行画面右侧出栏（不是弹窗，左侧格子变窄但实时画面、判定和计数照常更新），同一时间只开一个工位；换工位、关闭或离开运行页自动解锁（复用 `useFlowLock`）。按流程节点顺序只列出运行中可改的参数（不含 `needs_stop` 与有外部副作用的算子，复用 `ParamRow.tsx`），共用流程文件时写明一起改哪些工位，运行中若发现 `flow_revision` 与磁盘文件不一致则打开即提示停止再开始；收到外部 `config_changed` 时无改动自动重读、有改动提示而不丢弃改动。底部固定列出修改摘要与“应用”“放弃”按钮；应用后写明“从第 N 件起用新参数”（停机时写“存好了，下次开始运行时用”）并提供“改回去”（把最近一次应用的旧值再用新版本应用回去，原文件未写的发 `null`）。出错时保留未应用的改动，带 `node` 和 `param` 的加载错误标红对应行并展示服务原文；连不上或超时提示“不知道有没有改成”并重读流程确认，不自动重发。有没应用的改动时，关掉、换工位、换页面、退出登录都先问；正在应用时关不掉，等结果出来。登录失效时不为没应用的改动停住运行画面，这些改动不留。
- 开始、停止按钮只给工程师和管理员，两个按钮分开（连点两下不会刚开始就停掉）。开始失败的原因服务记在
  `last_error` 里，显示在运行画面上面。
- 选相机（任务 038）：流程页上给每个工位选，列出接口 3.3 找到的相机，要先停止运行。直连和厂商驱动（任务 043）都找得到的同一台相机列两行，
  选哪行就用哪种方式取图，参数留着；查重、对调时算同一台。只换工位文件里相机的 `driver` 和 `id`；
  原来写的 `features` 换相机时可以一起去掉（什么时候拍的几个留着），从模拟相机 `Fake_*` 换成真相机时默认去掉，真相机没有那些参数会
  开不了。选了别的工位在用的相机就对调。打不开的相机（`problem`）选不了，写明原因。工位文件里写的是 IP 时也认得出是列表里的哪一台。
- 一个工位用几台相机（任务 040）：同一个对话框里加、删、改名、换主相机，一次改一台。按钮上只写相机名，编号写在下面，8 台不用滚动。
  这个工位别的相机在用的那台选不了。新加的相机沿用第一台的拍照方式；原来是连续出图、没选过或者认不出来的，改成每 1000 毫秒定时拍一件。
  新加的相机正被别的工位用着时要勾上确认，那个工位从工位文件里去掉，流程文件留着。版本号按有没有几台相机的工位写 2 或 1，删到一台时
  去掉 `pair_window_ms`、恢复连续出图。
- 流程的输入跟着相机改（任务 040）：流程的图像输入和工位的相机名字对不上时，流程图上面写明要怎么改，点“改成和相机一样”就锁上流程、
  改草稿，能撤销，还要点保存。页面记着在相机窗口里改过、删过哪些名字，照着改，线跟着走；重开过页面就不知道了，把多出来的输入和
  多出来的相机按次序当成改了名，流程只有一个输入时总是接到主相机上。剩下的加上，或者连同接出去的线去掉。别的工位也用这个流程、相机又不一样时服务不让存，只写明是哪几个工位，不给按钮。
- 调曝光（任务 042）：流程页上点“调曝光”，要先停止运行。一次只发一个请求：有新的值先改（只发最后一次的），再拍一张，一秒最多 10 张。
  曝光的滑块按倍数走，最多拉到 1 秒，更长的在格子里填。存的是相机真正用的值（它会凑到自己的一格上），写进工位文件里这台相机的
  `features`：原来写过的就地换掉，没写过的加在最后，有自动曝光的前面加一条关掉它。没改过的不写。相机断开后重新打开，改过的值会再设一遍。
  关对话框、换相机时马上放开，不等正在拍的那张。
- 拍照方式（任务 034）：在流程页每个工位选一种，存在工位文件里，要先停止运行。只动触发的几个参数（`TriggerMode`、
  `TriggerSource` 等）和 `trigger`，别的照原样；工位文件里手写了界面设不出来的组合时显示“没选过”。只在保存那一下锁工位文件。
  等信号拍照的工位，运行画面上工程师多一个“拍一张”按钮，“丢帧”换成“没拍成”，最近一次没拍成的原因写在格子下面，
  不管信号是谁给的；后来的信号做完一件就清掉。
- 几台相机的拍照方式（任务 040）：对全部相机一起改，几台设得不一样时显示“没选过”，选了才统一。“连续出图”换成“定时拍照”，填间隔。
  接线触发时每台相机填自己的输入点（没单独填过的跟着第一台），另外填配对窗口，旁边写上次运行量到的几张图最多差多少、两件最短隔多少和
  建议值；间隔不到窗口两倍时，这里和运行画面都提醒调小。
- 模型页（任务 030）：所有人能看列表和详情，工程师能导入、下载、删除。导入时一次选好 `model.onnx` 和 `model.json`（可以带
  `train_report.json`），两个 JSON 看内容分，不看文件名：浏览器会把重名的下载改成 `model (1).json`。先把文件传上去（3.17），
  再导入（3.18）；名字重了改个名字再点，传过的不重传。下载是一个个文件，文件名前面加模型名，几个模型下到一个文件夹里分得清。
  还有流程在用的不能删。`evaluation_only` 的到处标“仅测试”。
- 模型页的“字模库”（`FontsView.tsx`，任务 037）：每个字模文件教过哪些字、每个字有几个样子，都画出来看。工程师能改错字、去掉教坏的
  样子（存的时候带读到的版本，别人改过就不让存），下载成 `<名字>.json` 拷到别的电脑再导入，删除；还有流程在用的不能删。
  教新的字在流程里做。
- 训练任务（任务 030）：模型页最上面一条写着正在跑的任务做到哪了，所有人都看得到；工程师能看日志（最后 200 行，跑着时
  每 2 秒读一次）、取消。没做成的写原因和怎么办，点“知道了”收起来（记在浏览器里）；做成的只在这个页面看着它做完时才说。
  权重在另一个分页里（装了训练环境、工程师才有）：联网下载，或者选在别的电脑上下好的文件；
  只能测试的下载前要勾上“我知道它不能交付给客户……”。下好的官方权重和自己的 `.pth` 在这里转换成模型，做完自动进模型库。
- 训练环境（任务 030）：没装、要更新、坏了的时候，模型页上面有一句说明，管理员另有按钮。点开先查显卡、磁盘、网络，用一句句话说清楚
  能不能用显卡、要占多少地方；下载来源、代理、位置改了就要重新查，查过才能开始。默认用国内镜像，镜像上没有的文件从官方网站下。
  装好以后“训练环境”分页里看版本和显卡，能重装、删除。
- 数据集（任务 030）：选整个文件夹，先在浏览器里挑出图片和标注、查名字和大小，再 4 个一起传，断了自己再试，出错了点“接着传”只传剩下的；
  中途取消就把传了一半的删掉。传完自动开始检查。标注错了改好以后用“补充文件”传同一个文件夹，路径一样的换成新的。
- 标注（任务 032）：标注页铺满窗口，改过就自动存（停 0.4 秒，翻图前马上存），断线时留着改动、自己重试，别人先改过同一张图时问用谁的。
  坐标都是原图的像素。选了“点选”“找相同”才开助手；开着时先把屏幕上这一块算好，手停下来再算下一张。助手给的画成虚线，收下以前不存。
  找相同的多要一些（把握 0.3 以上的都要来），拖滑块时在界面里筛，不用再问一次。自动标的也画成虚线，改一下、按回车就算确认；确认以后又
  撤销的回到没标，不会留下没人看过的标注。
- 开始训练（任务 030）：对话框里只有数据集、做什么、尺寸、从哪开始、轮数（或步数）和名字，其余收在“更多参数”里；检测的尺寸分 `RF-DETR`（默认 `nano`）和 `D-FINE` 两组（转换对话框仍只列 `MODEL_SIZES`，不含 D-FINE）；参数范围在界面里先查
  一遍（`trainProblem`），和服务的一样。没下初始权重（DINOv2 或对应尺寸的 D-FINE COCO 权重）时就地能下；接着训练只列相同结构与尺寸的模型。检测正在运行时按钮变成“停止运行并开始训练”，确认以后先停再开始，
  训练完不自动恢复运行。训练记录的列表只放 `train` 任务；正在跑的那个以推送为准。
  训练这几页的端到端测试把 `training.json` 里的 Python 指到假的训练程序 `oi_fake_child`，不联网。
- 显卡加速（任务 033）：“模型”页的“显卡加速”分页，工程师和管理员看得到，服务说 `unavailable` 时不显示。安装的对话框给出文件的官方和
  国内镜像地址，在哪台电脑上下都行；先传文件（3.17）再装（3.25），装以前要勾选同意 NVIDIA 的协议。检查没通过时按 `reason` 写怎么办
  （`acceleration.ts`），英文原文收在下面。运行画面每一格写着用的是“显卡”还是“CPU”。NVIDIA 不许公开性能数据，所以测速度的结果旁边有一句提醒。
- 流程图（任务 024）：流程文件宽松地读，认不出的地方（节点没有 `id`、ID 重复、输入不是字符串等）列出来，能画的
  照画。流程输入画成节点（`Image` 类型的叫“相机图像”）；注册表里没有的算子（插件没加载）照样画、标红，输出端口
  按别处的引用推出来。节点的位置存在节点的 `ui` 里（`{"x": ..., "y": ...}`），流程输入的位置存在顶层的
  `ui.inputs.<名称>` 里。没写位置的节点自动排，不用布局库：列号是从流程输入出发的最长依赖路径（流程输入第 0 列，
  算子至少第 1 列），同一列按文件里的顺序从上到下，各列竖直居中；只有一部分写了位置时，没写的那些按自动排好的
  相对位置整块放到写了的下面。
- 流程页：React Flow 和流程页单独打成一个包，打开流程页时才加载，只看运行画面的电脑不用下载。适应窗口时最多
  放大到原大。收到 `config_changed`（有人改了工位文件或流程）时重新读工位文件和流程（正在改时等改完再读）。
  流程和别的工位共用时写明；流程文件不在、不是合法的 JSON、工位文件有错时说明原因。
- 改流程：每个操作拿流程文件的内容，返回改好的新内容，原来的不动，撤销、重做存的就是整份内容。只动改到的地方，
  文件里界面不认识的字段原样留着。节点 ID 和连线的规则同服务加载流程；连到已经接了线的输入时换掉原来那条。
  结构认不全或含超过 2^53 的整数（浏览器读不准，保存会悄悄改掉值）的流程文件界面不让改，要先手工改好。
  连续按方向键挪同一批节点（间隔不超过 1 秒）合成一步撤销。
- 改流程的锁（接口文档 3.7）：工程师点“编辑”先锁定（拿编号），每 30 秒按编号续期（`POST ?id=`）；点“完成”、
  换工位、离开流程页时按最后拿到的编号解锁（`DELETE ?id=`）。别人锁着时写明是谁、从什么时候开始；管理员在旁边
  看到“强制解锁”按钮，确认后按那把锁的编号发 `DELETE ?id=`（期间换了人则服务返回 204 不动新锁）。按编号续期在
  锁已不在时返回 409 `lock_lost` 且不新建锁，按编号解锁碰不到别人的锁；锁丢了变成只读，草稿留着，点“重新锁上”
  发不带编号的 `POST` 拿新锁继续改。
- 在画布上改：锁上以后左边出现算子列表（按层分组，顺序同处理链，能按中文名、算子名、说明搜索），拖进画布
  （放在鼠标放下的地方）或者点一下（放在画布中间附近、不和别的节点重叠的空地上）加节点，画布变窄了所以重新
  适应窗口；从输出端口拉到输入端口连线，连不上时说明原因；选中按 Delete 删（流程输入删不了）；
  拖动节点；按住 Ctrl 或 Command 点选多个节点；Ctrl+Z、Ctrl+Y 撤销、重做。开始改时先把自动排的位置写进内容，
  免得挪一个节点、连一条线别的节点跟着重排。有没保存的改动时，点“完成”、换工位、离开流程页、退出登录先确认，
  关页面、刷新由浏览器问。
  React Flow 的节点每次都是从流程内容重新算的，要把它量出来的大小（`measured`）带回去，不然它会扔掉量好的端口
  位置重新量，量好之前连线画不出来。
- 参数面板：改流程时在画布右边，只选了一个节点时按算子声明的参数生成开关、整数、小数、下拉框、路径、文字，
  显示单位和范围；超出范围、填得不对标红（规则同服务加载流程）。恢复默认值是从文件里删掉这一项。advanced 的
  收在“更多参数”里，里面有问题时先展开。文字和数字按回车或离开输入框才写进流程（一次撤销一步），开关和下拉框
  一改就写。文件里有算子没有的参数时说明，能删掉。加节点后选中它，面板直接显示它的参数。选中的节点由
  `FlowEditor.tsx` 管，画布只报告点选、框选。
- 选模型（`ModelPicker.tsx`）：检测、分割、缺陷检测算子的 `model_path` 上面多一个下拉框，列模型库里任务对得上的模型
  （算子名的第一段就是任务），选中后写相对流程文件所在目录的路径，不在一个盘上时写绝对路径。训练报告里有建议阈值的，
  点一下填进阈值参数。路径照旧能手写：指着模型库里的模型时下拉框跟着选中，任务对不上、用不了、仅测试的写明。
  读文字（`read.ocr`）用自己的模型时，`det_model_path`、`rec_model_path` 也这样选。
- 选字模（`FontPicker.tsx`）：`read.ocr_font` 的 `font_path` 上面也多一个下拉框，列字模库（接口文档 3.28）里的文件，写明教过哪些字。
- 教字模（`TeachFontDialog.tsx`，纯函数在 `flow/teach.ts`）：点“教字模…”，用试跑面板里选的图，把这个节点的 `teach` 打开试跑一次
  （只跑它和它前面的节点，`useTeachRun.ts`），图上的字一个个框出来。写上图上是什么，每个字就对上了；行数、字数对不上时写明差在哪。
  单个字能改、能不要；每种字默认最多留 5 个样子。存成新的字模文件，或者加进已有的：先重新读再加，靠版本号不盖掉别人刚存的。
  存好以后 `font_path` 指过去，再试跑一次看效果。
- 改节点 ID 在参数面板最上面（流程输入的名字对应工位的相机，不能改）：按回车或离开输入框才改，不能用的标红、
  不改；改了以后别的节点连到它的输入、流程输出跟着改，还选着它。运行结果按 `<节点ID>.<端口名>` 给，名字也跟着变。
- 工件编号取自（流程 JSON 的 `part_id_from`）：流程里有文字输出（读码、读文字的“内容”）时，没选节点或者选中那个节点，参数面板里多一个
  下拉框，选它就把读到的第一行当工件编号。删掉那个节点就改回不从图上读，改节点 ID 跟着改。
- 流程输出：改流程时输出端口上的“输出”是按钮，点一下切换。文件里没写 `outputs`（全部输出端口都是流程输出）时，
  第一次切换先写成全部输出端口再改。插件没加载的算子不给切换：它的输出端口是按引用推出来的，去掉流程输出可能
  连端口一起不见了。
- 保存（接口文档 3.5）：“保存”或 Ctrl+S 把改好的整份内容 `PUT` 回去，`If-Match` 带读到的版本，保存过以后带
  上一次保存回来的版本。改流程的操作只动改到的地方，所以位置写在节点的 `ui` 里（`ui` 里别的键留着）、界面不认识
  的字段和键的顺序照原样、参数只有文件里本来有的和改过的（恢复默认值的已经删掉）。输入框里填了还没写进流程的，
  先离开输入框写进去再保存。共用的流程先确认。出错时说明原因（`saveErrors.ts`）：运行中、锁丢了、别人改过
  （不覆盖，要丢掉改动重新读）、相机对不上；加载出错能对应到节点的（`error.node`）把节点标红、选中。
- 运行中（包括正在开始、正在停止，按 WebSocket 推来的运行状态）“保存”是灰的，旁边说明原因；可以接着改，
  停止运行以后再保存。刚开始运行、界面还不知道时服务返回 409 `running`，照上面说明。
  运行状态快照与启停请求按发送顺序编号，忽略早于新状态推送或重连的旧回复。节点 ID 不合法或数字无法解析时，
  保存、手动和自动试跑都暂停，避免用上次的值。改正或在对应输入框按 Esc 后恢复。
- 保存前检查（`check.ts`）：点保存先在界面上按服务加载流程的规则查一遍：至少一个节点、节点 ID 不重复、算子在
  注册表里、输入都接了线、两端类型相同、不成环、参数的类型和范围对、没有算子没有的参数、流程输出都在。有问题就
  列出来，不保存；点一项选中那个节点，挪到画布中间；改着的时候列表跟着变，都改好了就收起。界面查的和服务查的
  可能有出入，所以留了“仍然保存”，交给服务查，加载不了的服务照样不保存。流程的输入和相机对不对得上只由服务查。
- 新建流程（接口文档 3.5）：工位的流程文件不在时，看的人看到“流程文件不存在”；工程师看到一个空流程和“新建流程”
  按钮。空流程的输入按工位文件里这个工位的相机（`input`，默认 `image`），类型都是 `Image`，没写 `outputs`（放进来的
  节点的输出端口都是流程输出）。点了照常锁定、改；第一次保存带 `If-None-Match: *` 建文件（别人刚建好时 412
  `file_exists`，不覆盖），以后照常带 `If-Match`。没放节点不能保存（流程不能没有节点）。
- 重新读：收到 `config_changed`、自己保存过以后，流程页重新读工位文件和流程；正在改（点了“编辑”到点“完成”）
  时先不读整份流程，改完再读，不然改到一半的东西没了。正在改时收到工位文件的 `config_changed`，只重读这个工位的
  流程路径和共用名单：名单变了，保存前按新名单重新确认；路径变了，变成只读，不再续期、不再解锁、暂停试跑，改动留着，
  点“完成”后读新的流程文件；工位文件有错或暂时核对不了时，同样暂停续期、解锁、保存和试跑，保留草稿，改好后自动或
  点“重新核对”恢复。
- 试跑面板（`TryPanel.tsx`，接口文档 3.8、3.12）：改流程时点“试跑面板”在画布右边打开。列出这个工位留着的帧和样图
  的缩略图（长边不超过 160），先选最新的一帧；选的图按长边不超过 1024 取来显示。打开时、开始和停止运行时重新列：
  每次运行检测序号都从 1 开始，所以按序号加时间认是不是同一帧。选的帧、样图没了（404）时说明原因再列一遍。
  点“上传样图”选文件，或者把文件拖到面板上，传成样图：浏览器不等服务的 `100 Continue`，所以先在界面上按大小挡
  （空文件、超过 64 MiB 的不传），名字截到 255 字节；传好的选上。拖到面板外面松开的文件挡掉，不然浏览器会打开
  这个文件、离开界面。样图能删。
- 试跑（接口文档 3.11）：点“试跑”，或者打开“改了就试跑”（流程或者图变了，停手半秒以后自动跑），用正在改的流程
  在选的图上跑一次。发出去的流程去掉顶层和节点的 `ui`（只是位置）：挪节点不算改了流程，服务也能接着用加载好的
  流程。同一时间只发一个请求：跑着的时候又改了，这次的结果不用，跑完马上跑最新的。说明流程跑了多久、加载用了
  多久；用的是服务留着的流程时能“重新加载再跑”（`reload`，模板图、模型换过了时用）。没跑起来时说明原因
  （`tryRun.ts`）；能对应到节点的，点“试跑”跑的直接选中它，自动跑的不抢选中，点说明里的按钮再选。运行中
  “试跑”和“保存”一样是灰的。关面板、切图、改流程、开始运行后，迟到的成功和失败回复都不再写回。
  关掉自动试跑时也清掉正在排队的请求。
- 试跑结果：每个节点下面写一行状态、耗时和输出的简要（`tryRun.ts` 的 `nodeResultText`，例如“12.3 ms · 1 个位姿”
  “1.5 ms · 宽 12.034 mm 合格”），写在节点外面，不改节点的大小；出错的标红，没跑到、跳过的变灰（跳过的悬停
  说明原因）。选中一个节点，参数下面列出它这次的结果和全部输出端口（简要，点开看原始数据）。关了试跑面板就
  不再写。窗口不宽（1600 像素以下）时开着试跑面板收起算子列表，给画布留地方。
- 试跑的图上画全部节点的输出（`TryImageView.tsx`，和运行画面一样用 `drawPreview` 和 `overlay.ts`，按原图坐标画，
  面板里的图是缩小过的也按头里的整数缩小倍数 k 对齐，原图单边可超过 65535）。图上面一行列出有东西可画的节点，勾掉的不画，再跑、换图都照旧，关了面板才忘掉。
  叠加超过 500 个图形时显示提示，展开输出端口的原始数据可以看服务返回的完整 JSON 值。
- 几台相机的工位试跑（任务 040）：留帧、记录一次选一整件；样图每台相机各选一张，第一次选的一张先给每台都用上。图上面一行按相机切换，
  只换底图和画在上面的结果，不重新试跑。选中一个节点就切到它的坐标所在的那台相机；它的上游不止一台相机时，结果没有对应的图，
  不画，只在参数下面列出。教字模用读字节点那台相机的图。这一件拍了以后加过、改过相机时，说明对不上，让人重新选。
- 放大看（`TryZoom.tsx`）：点图右上角的“放大”或者双击图，铺满窗口看（模态的 `<dialog>`，Esc 关掉，焦点回到“放大”）。
  先画面板里的小图，同时按原图的长边（最多 4096）再取一次；取不来时说明，接着看小图。滚轮按光标所在的地方放大缩小，
  按住拖动挪图，“适应窗口”“原图大小”和放大、缩小按钮（键盘 0、1、+、-）；最多放大到一个原图像素占 32 个屏幕像素，
  一个图像素占两个以上画布像素时不做平滑，看得清每个像素；只画看得见的那一块。“图上画”的开关和面板里的是同一套。
  拖到对话框上的文件不传成样图，也不让浏览器打开。
- 编译出的 `index.html` 带内容安全策略：脚本、样式、连接都只允许本站（`vite.config.ts`）。编译目标是 Vite 8 的默认值：
  Chrome 和 Edge 111 以上、Safari 16.4 以上。
- 不加路由、状态管理、组件库、图标库和字体文件，中文用系统字体。

开发时先起服务，再起 Vite 的开发服务器。Vite 把 `/api`（含 WebSocket）转给服务，服务看到的 `Host` 和 `Origin`
都是 `localhost:5173`，当成同源，不用加 `--allow-origin`：

```sh
./build/dev/bin/oi_station tests/data/cli/live_test_pattern.json --plugins build/dev/bin/test_plugins
cd ui
npm run dev    # 打开 http://localhost:5173/；服务不在 127.0.0.1:8640 时设环境变量 OI_STATION_URL
```

`npm run e2e` 先编译界面，再起 `build/dev` 里的 `oi_station`（编在别处时设 `OI_BUILD_DIR`）。第一次跑之前
`npx playwright install chromium`；本机已经有 Chromium 时可以设 `OI_CHROMIUM_PATH` 指过去。
其中还有运行画面的截图（1366×768 和 1920×1080 下 1、2、4、6 个工位，同时检查不出滚动条、数不被裁掉）、
流程编辑器的截图（`flowScreenshots.spec.ts`：1366×768 和 1920×1080 下改流程、试跑，同时检查不出滚动条，
栏里的按钮、节点上的字不被裁掉）和性能测试（4 个工位、每个每秒 10 张长边 1024 的预览图，跑 10 秒：每格画出的
不少于收到的 80%，主线程没有超过 200 毫秒的长任务），截图和 `performance.json` 都在 `ui/test-results/`，
CI 上传为 `ui-test-results`。

工控机上用 Edge 的应用模式打开（没有地址栏的窗口），操作工的电脑可以全屏：

```bat
oi_station D:/line1/station.json --plugins plugins --ui-dir ui
start msedge --app=http://127.0.0.1:8640/
start msedge --kiosk http://127.0.0.1:8640/ --edge-kiosk-type=fullscreen
```

不做原生外壳程序（套 WebView2 的窗口）：编译它要用的 WebView2 SDK 是微软的“专有免费”许可，不在白名单里
（任务 023、025 的“不做”）。Windows 安装包在开始菜单里放的也是 Edge 的应用模式。

## 安装目录（`cmake --install`）

`cmake --install <编译目录> --prefix <目录>`（Visual Studio 这类多配置生成器再加 `--config Release`）装出来的目录，
规则在 `cmake/OiInstall.cmake`（任务 025）。Windows 安装包就从这里取文件：

| 路径 | 内容 | 组件 |
|---|---|---|
| `bin/` | `oi_cli`、`oi_station`、`oi_core`；Windows 上还有它们要用的 vcpkg 的 DLL；打开 `OI_WITH_OPENSSL` 时有 OpenSSL 的两个动态库 | `core` |
| `bin/plugins/` | 插件；Windows 上还有插件要用的 vcpkg 的 DLL | 插件的 `COMPONENT`，默认 `core` |
| `bin/plugins/onnxruntime/`、`bin/plugins/openvino/` | 推理运行库和它们的许可证，和编译目录里一样 | `onnxruntime`、`openvino` |
| `bin/plugins/ocr_models/<模型>/` | 文字识别的模型 PP-OCRv6（`model.onnx`、`model.json`）；打开 `OI_WITH_OCR_MODELS` 才有 | `ocr` |
| `training/` | 训练工具 `oi_tools/` 和 uv，给 `oi_station --training-tools`；打开 `OI_WITH_TRAINING_TOOLS` 才有 | `training` |
| `bin/python/` | 跑 Python 算子用的：`openinspect/` 和 `runtime/`（CPython、numpy、OpenCV）；打开 `OI_WITH_PYTHON`、在 Windows 上才有 | `python` |
| `ui/` | 界面：`OI_INSTALL_UI_DIR`（默认 `ui/dist`）里的文件，没编译界面时不装 | `core` |
| `licenses/` | 许可证全文，每个组件一个子目录（见下） | 跟着各自的文件 |

- 装出来的和编译目录里 `bin/` 一个样子，程序按同样的相对位置找插件和库。CTest 的 `oi_install_tree` 装一遍，检查
  文件都在，测试程序、`bin/test_plugins/` 和导入库没装进去，装好的 `oi_cli` 能加载装好的全部插件（推理后端是
  available），装好的 `oi_station --help` 能运行。
- 组件：`core` 是核心、两个程序、其余插件、界面和许可证；`camera` 是 `acquire.aravis`、`acquire.gentl` 和 Aravis、GLib、libusb 等 DLL；
  `onnxruntime`、`openvino` 是推理后端插件和运行库；`training` 是训练工具，只装在训练电脑上；`ocr` 是文字识别的模型；
  `python` 是 Python 算子的运行环境。安装包按组件取（`cmake --install ... --component camera`）。
  同一个 DLL 可能几个组件都有（例如 OpenCV 和 zlib 的 DLL，用它们的插件分在不同组件里），装的是同一个文件。
  Windows 的导入库（`.lib`）在组件 `devel`，默认不装。
- Windows：vcpkg 的 DLL 由 vcpkg 的 `x_vcpkg_install_local_dependencies` 按每个程序、插件实际用到的找齐，装在它旁边，
  和编译时 vcpkg 复制进编译目录的一样。插件按完整路径加载，它要的 DLL 先在插件自己的目录里找，不找 `bin/`，所以
  `bin/plugins/` 里也有一份。VC++ 运行库不装，安装包带微软的 `vc_redist.x64.exe`（`third_party/dependencies.json`）。
- macOS、Linux：RPATH 是相对的（`@loader_path`、`$ORIGIN`；插件另加上一级目录），整个目录挪走也能用。只有相机插件
  还按绝对路径找编译目录里 vcpkg 编成动态库的 Aravis、GLib、libusb；出 macOS、Linux 的发行版时再把它们带上。
- `licenses/` 下：`OpenInspect/`（本仓库的 LICENSE、NOTICE）；`third_party/` 下每个带源码的组件一个目录；
  `vcpkg/<包>/copyright`；`onnxruntime/`、`openvino/`、`openssl/`、`uv/`；`ui/licenses.txt`（界面打包进去的 npm 包）。
  `vcpkg/` 只收 `third_party/dependencies.json` 里登记为随程序带的包（`kind` 为 `cpp`，`use` 为 `link-static` 或
  `link-dynamic`，`name` 就是 vcpkg 的包名）。只在编译机上用的包不收，例如 pkgconf、GLib 编译时用的 gettext
  命令行工具、vcpkg-cmake：Windows 上它们和要带的包装在 vcpkg 的同一个目录里。
- 安装包的版本就是根 `CMakeLists.txt` 里 `project()` 的版本（现在 0.1.0）。
- 打包工作流 `.github/workflows/package.yml`：手动触发、打 `v*` 标签、PR 改了 `packaging/` 等打包文件时，在
  windows-latest 上编 Release（相机、ONNX Runtime、OpenVINO、训练工具、文字识别的模型、Python 算子的运行环境都打开），先装一遍整套目录检查（装好的 `oi_cli` 加载全部
  插件、两个推理后端 available、用模拟相机 `Fake_1` 跑 3 件），再调 `packaging/windows/build_installer.ps1` 打安装包，
  用 `.github/scripts/test_installer.ps1` 在这台机器上静默安装、覆盖安装、加装“Python 算子”并跑一个脚本、加装“模型训练”并把训练环境
  真的装一遍（处理器版，从 PyPI 下载约 440 MB）、卸载、装到带空格和中文的目录再卸载，逐项检查服务、接口、防火墙、开始菜单、数据目录权限。安装包上传为 artifact；打标签时附到一个草稿 Release 上。
  NSIS 用官方的 zip，校验 SHA256；VC++ 运行库用编译这次 Release 的 Visual Studio 带的 `vc_redist.x64.exe`。

## Windows 安装包

Windows 10/11（64 位）工控机上的安装、程序目录与数据目录分工、登录账号管理、端口与局域网访问配置、升级卸载、
静默安装参数（`/S`、`/D=`、`/LAN=`、`/PORT=`、`/TRAINING=`、`/GPU=`、`/OCR=`、`/PYTHON=`）、SmartScreen 提示与排障日志位置，见 `docs/install-windows.md`。
