# 015 ONNX Runtime 推理后端插件 infer.onnxruntime

- 负责人：antigravity（待 Max 确认；引入方式是 Max 2026-12-08 在卡片上选的“官方包 1.32，加载前关遥测”）
- 分支：`agy/015-infer-onnxruntime`
- 依赖：契约 PR #45（推理后端注册到 `Registry`，ABI 3）和 #46（ONNX Runtime 1.32.0 官方包、`oi/platform.h`）。
  **两个都合并之后**再从最新的 `main` 拉分支。

## 目标

实现推理后端插件 `infer.onnxruntime`：用 ONNX Runtime 1.32.0 的 CPU 执行提供器跑 ONNX 模型。以后的检测、分割、
缺陷算子在 `init()` 里通过 `Registry::createBackend` 拿到它（见 `docs/ARCHITECTURE.md` 的“推理后端”）。
它是 AGENTS.md 里的兜底后端，TensorRT 和 OpenVINO 以后另开任务。

## 要做

### 1. 插件骨架

- 目录 `plugins/infer_onnxruntime/`，在 `plugins/CMakeLists.txt` 里用 `if(OI_WITH_ONNXRUNTIME)` 包住 `add_subdirectory`。
- `oi_add_plugin(infer_onnxruntime SOURCES ... LIBS oi::onnxruntime_headers)`，再调用
  `oi_copy_onnxruntime_runtime(oi_plugin_infer_onnxruntime)`。**不链接** ONNX Runtime 的库。
- `oi_register_plugin` 里只调用 `r->addBackend(&createBackend)`，不注册算子。
- `BackendInfo`：
  - `name` 为 `infer.onnxruntime`，`version` 为 `0.1.0`，`priority` 为 100；
  - `license` 为 `MIT AND Apache-2.0 AND BSD-2-Clause AND BSD-3-Clause AND BSL-1.0 AND MPL-2.0 AND Zlib AND curl AND blessing`
    （插件自己的 Apache-2.0 加上 `dependencies.json` 里 onnxruntime 的表达式）。
- 工厂函数只构造对象，**不能**加载 ONNX Runtime：`addBackend` 注册时会调用一次工厂取 `info()`。

### 2. 加载 ONNX Runtime（每个进程只做一次）

用函数内的静态变量保存结果（C++11 起初始化是线程安全的）：成功时是 `const OrtApi*`，失败时是错误信息。顺序不能变：

1. `oi::setEnvironmentVariable("ORT_DISABLE_TELEMETRY", "1")`。官方包默认打开遥测，这一步必须在加载之前。
2. 用 `oi::modulePath(&kAnchor)`（`kAnchor` 是插件里的一个静态变量）得到插件路径。库的路径是
   `<插件所在目录>/onnxruntime/` 加上 `OI_ONNXRUNTIME_LIBRARY_NAME`（`oi::onnxruntime_headers` 定义的宏）。
3. `oi::loadLibrary`，再 `oi::findSymbol(handle, "OrtGetApiBase")`。
4. `GetApi(ORT_API_VERSION)`，返回空说明库和头文件的版本对不上。
5. `Ort::InitApi(api)`。`oi::onnxruntime_headers` 定义了 `ORT_API_MANUAL_INIT`，不先调用它就用 C++ 接口会崩溃。
6. 创建进程里唯一的 `Ort::Env`（日志级别 WARNING），所有会话共用。

- `available()` 返回加载是否成功。第一次调用会加载库，之后直接返回。
- 加载失败时 `available()` 返回 false，`load()` 返回 `kUnavailable`，消息里带库的路径和失败原因。

### 3. `load(spec)`

- 同一个实例第二次调用返回 `kFailedPrecondition`。
- `precision` 只支持 `"fp32"`，`device` 只支持 `"auto"` 和 `"cpu"`；其它值返回 `kInvalidArgument`。
- `options` 只看 `onnxruntime.` 开头的键，别的前缀忽略。`onnxruntime.` 开头但不认识的键返回 `kInvalidArgument`。支持两个键：
  - `onnxruntime.intra_op_threads`：整数，≥ 0，0 表示用 ONNX Runtime 的默认值；
  - `onnxruntime.graph_optimization`：`disable`、`basic`、`extended` 或 `all`，默认 `all`。
- 模型路径是 UTF-8。Windows 上 `ORTCHAR_T` 是 `wchar_t`，用 `std::filesystem::u8path(p).wstring()` 转换。
  文件不存在返回 `kNotFound`，不是合法模型返回 `kInvalidArgument`。
- 记下每个输入、输出的名字、形状（动态维度记为 -1）和元素类型，供 `inputs()`、`outputs()` 和 `infer()` 使用。
- 支持的元素类型：float、double、int8、uint8、int16、uint16、int32、int64、bool。模型里有别的类型（例如 float16、
  string）时返回 `kInvalidArgument`，消息里写明是哪个输入或输出。
- ONNX Runtime 的 C++ 接口出错会抛 `Ort::Exception`。所有对外的方法都要接住异常转成 `Status`，插件边界不抛异常。

### 4. `infer(inputs, outputs)`

- 检查参数，不对就返回 `kInvalidArgument`：
  - 输入个数和 `inputs()` 一致；
  - `name` 为空，或者和模型的输入名相同；
  - 维数相同，形状里没有负数，非动态维度和模型一致；
  - `data.size()` 等于形状各维之积。
- `load()` 之前调用返回 `kFailedPrecondition`。
- 输入按模型的类型转换：
  - float 不拷贝，直接用调用方的数据建张量；
  - 整型先四舍五入再转换；
  - bool 取 `值 != 0`。
- 输出一律转成 float：
  - `*outputs` 调整成 `outputs()` 的个数，按顺序写入名字、形状和数据；
  - 用 `assign`、`resize`，不要重新构造 vector：调用方每次传同一个 vector，容量够时不应再分配内存。

### 5. `oi_cli` 列出推理后端

- `oi_cli [插件目录]` 列完算子之后，再列已注册的推理后端：名字、版本、优先级，以及本机是否可用。
- 在 `OI_WITH_ONNXRUNTIME` 打开时加一个 CTest，检查输出里有 `infer.onnxruntime`。
  - 用 `tests/cli/check_cli.cmake` 写，它同时检查退出码和输出。

### 6. 测试

新建 `tests/plugins/test_infer_onnxruntime.cpp`，加在 `tests/CMakeLists.txt` 的 `if(TARGET oi_plugin_infer_onnxruntime)` 里。
它像其它插件测试一样，用 `PluginLoader` 按路径加载插件。

#### 测试模型

`.onnx` 文件不能提交（AGENTS.md 第 7 节），也不要为此引入新的依赖（例如 Python 的 `onnx` 包）。测试在运行时自己拼出
模型的 protobuf 字节，写到临时目录（目录名带中文）再加载：

- 写几个小函数：varint、字段头（字段号 << 3 | 类型，0 为 varint，2 为按长度）、按长度的子消息。
- 拼两个模型，`ir_version` 都是 8，`opset_import` 都是 domain 为空、version 为 17：
  - **乘法模型**：输入 `x` 为 float，形状 `[N, 3]`，`N` 是动态维度；输出 `y = x * 2`。2 是名为 `two` 的 float 标量
    initializer，节点是 `Mul(x, two) -> y`。
  - **类型转换模型**：输入 `n` 为 int64，形状 `[2]`；节点是 `Cast(n) -> m`，属性 `to = 1`（FLOAT）；输出 `m` 为 float。
- 用到的字段号（onnx.proto）：
  - ModelProto：`ir_version` = 1，`graph` = 7，`opset_import` = 8。
  - OperatorSetIdProto：`domain` = 1，`version` = 2。
  - GraphProto：`node` = 1，`name` = 2，`initializer` = 5，`input` = 11，`output` = 12。
  - NodeProto：`input` = 1，`output` = 2，`name` = 3，`op_type` = 4，`attribute` = 5。
  - AttributeProto：`name` = 1，`i` = 3，`type` = 20（INT = 2）。
  - TensorProto：`dims` = 1，`data_type` = 2（FLOAT = 1，INT64 = 7），`name` = 8，`raw_data` = 9（小端字节）。
  - ValueInfoProto：`name` = 1，`type` = 2。TypeProto：`tensor_type` = 1。
  - TypeProto.Tensor：`elem_type` = 1，`shape` = 2。
  - TensorShapeProto：`dim` = 1。Dimension：`dim_value` = 1，`dim_param` = 2（动态维度写一个名字，例如 `"N"`）。

#### 要测的

- 插件加载后 `listBackends()` 里有 `infer.onnxruntime`，优先级 100；`createBackend("auto")` 能拿到它；`available()` 为 true。
- 加载之后 `std::getenv("ORT_DISABLE_TELEMETRY")` 是 `"1"`。MSVC 会对 `std::getenv` 报 C4996，测试目标在 MSVC 下定义
  `_CRT_SECURE_NO_WARNINGS`，写法照 `tests/CMakeLists.txt` 里的 `oi_platform_tests`。
- 乘法模型：
  - `inputs()`、`outputs()` 的名字是 `x`、`y`，形状是 `[-1, 3]`；
  - N = 1 和 N = 2 都能算出 2 倍的结果；
  - 用同一个 `outputs` 连续推理两次，第二次 `data()` 指针不变。
- 类型转换模型：传入 `[3, -2]`，得到 `[3, -2]`。
- `load()` 的错误：
  - 第二次调用，返回 `kFailedPrecondition`；
  - 文件不存在，返回 `kNotFound`；
  - 文件里是几个随便的字节，返回 `kInvalidArgument`；
  - `precision` 为 `"fp16"`、`device` 为 `"cuda:0"`、`onnxruntime.nope`、`onnxruntime.intra_op_threads` 为 `"abc"`，
    都返回 `kInvalidArgument`；
  - `tensorrt.cache_dir` 被忽略，`onnxruntime.intra_op_threads` 为 `"2"` 能加载。
- `infer()` 的错误：
  - `load()` 之前调用，返回 `kFailedPrecondition`；
  - 输入个数不对、名字不对、元素个数和形状不符、第二维不是 3，都返回 `kInvalidArgument`。

### 7. 文档

`docs/ARCHITECTURE.md` 的“推理后端”一节末尾补一段 `infer.onnxruntime`：只用 CPU，支持的元素类型和两个选项，
ONNX Runtime 放在插件旁边的 `onnxruntime/` 目录、加载前关遥测。

## 不做

- GPU 和别的执行提供器（CUDA、TensorRT、DirectML、CoreML），FP16、INT8，IO binding。
- 读取 `model.json`。这是以后检测算子的事。
- 契约文件（AGENTS.md 第 3 节）一律不改。发现契约不够用，在 PR 里写出来。

## 验收

- [ ] Mac 上 `cmake --preset dev -DOI_WITH_ONNXRUNTIME=ON && cmake --build --preset dev && ctest --preset dev` 通过
- [ ] CI 全绿：`cpp` 三个平台都打开了 ONNX Runtime
- [ ] `python3 tools/check_licenses.py` 通过
- [ ] 构建后插件旁边有 `onnxruntime/`，里面是动态库、LICENSE、ThirdPartyNotices.txt、Privacy.md
- [ ] PR 描述写明在哪个平台验证过

## 待确认

- 无
