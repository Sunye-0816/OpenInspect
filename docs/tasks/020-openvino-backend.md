# 020 OpenVINO 推理后端插件 infer.openvino

- 负责人：antigravity，Claude 审查（Max 2026-12-10 在卡片上选了“OpenVINO 加速 + 界面调研”，卡片上写的是
  OpenVINO 交给 Antigravity；以本任务单 PR 上 Max 的批准为准）
- 分支：分两个 PR，按顺序做，同一时间只开一个：
  1. `agy/020-infer-openvino`：插件、测试、`oi_cli` 列表和文档；
  2. `agy/020-device-precision`：检测和缺陷算子加 `device`、`precision` 参数，以及 Mac 上和 ONNX Runtime 的对比。
- 依赖：契约 PR #74（OpenVINO 2026.5.0 的下载、`oi::openvino_headers`、`oi_copy_openvino_runtime`）。
  **它合并之后**再从最新的 `main` 拉分支。

## 目标

实现推理后端插件 `infer.openvino`：用 OpenVINO 2026.5 在 CPU（以及 x86 上的 Intel 核显）上跑 ONNX 模型。
它的优先级 200 高于 ONNX Runtime 的 100，打开以后检测、缺陷算子的 `backend: "auto"` 会先选它。
目的是在没有 NVIDIA 显卡的工控机上把深度学习这一步提速：019 实测 Dinomaly small 在 Mac M2 的 CPU 上用 ONNX Runtime
一张图 242 ms，RF-DETR Medium 278 ms，都超过 200 ms 节拍。

## 要做

### 1. 插件骨架

- 目录 `plugins/infer_openvino/`，在 `plugins/CMakeLists.txt` 里用 `if(OI_WITH_OPENVINO)` 包住 `add_subdirectory`。
- `oi_add_plugin(infer_openvino SOURCES ... LIBS oi::openvino_headers)`，再调用
  `oi_copy_openvino_runtime(oi_plugin_infer_openvino)`。**不链接** OpenVINO 的库，**只用 C 接口**
  （`#include <openvino/c/openvino.h>`），不用 C++ 接口（原因见 AGENTS.md 第 8 节“需要 OpenVINO 的部分”）。
- `oi_register_plugin` 里只调用 `r->addBackend(&createBackend)`，不注册算子。
- `BackendInfo`：
  - `name` 为 `infer.openvino`，`version` 为 `0.1.0`，`priority` 为 200；
  - `license` 为 `Apache-2.0 AND MIT AND BSD-3-Clause AND BSL-1.0 AND Zlib`（插件自己的 Apache-2.0 加上
    `dependencies.json` 里 openvino 的表达式）。
- 工厂函数只构造对象，**不能**加载 OpenVINO：`addBackend` 注册时会调用一次工厂取 `info()`。

### 2. 加载 OpenVINO（每个进程只做一次）

用函数内的静态变量保存结果（C++11 起初始化是线程安全的）：成功时是函数表和 `ov_core_t*`，失败时是错误信息。

1. 用 `oi::modulePath(&kAnchor)` 得到插件路径。C 运行库的路径是 `<插件所在目录>/openvino/` 加上
   `OI_OPENVINO_C_LIBRARY_NAME`（`oi::openvino_headers` 定义的宏）。
2. `oi::loadLibrary`，再用 `oi::findSymbol` 逐个取用到的函数。函数指针的类型用 `decltype(&ov_xxx)` 取自头文件，
   写法照 `tests/openvino/test_openvino_runtime.cpp`（那里已经验证过三个平台都能这样用）。缺任何一个都算加载失败。
3. `ov_get_openvino_version` 检查版本以 `OI_OPENVINO_VERSION` 开头。
4. `ov_core_create` 创建进程里唯一的 `ov_core_t`，所有实例共用（OpenVINO 的 Core 可以多线程同时编译模型）。
   进程退出时**不要**释放它，也不要调用 `ov_shutdown`：插件不卸载，退出时各库的析构顺序不可控。

- `available()`：加载成功，并且 `ov_core_get_available_devices` 里有 `CPU`。第一次调用会加载，之后直接返回。
- 加载失败时 `available()` 返回 false，`load()` 返回 `kUnavailable`，消息里带库的路径和失败原因。
- 每个出错的 C 接口调用都把 `ov_get_last_err_msg()` 的内容放进返回的 `Status` 消息。

### 3. `load(spec)`

- 同一个实例第二次调用返回 `kFailedPrecondition`。
- `device`：
  - `"auto"` 和 `"cpu"` 用 OpenVINO 的 `CPU`。`auto` 不用 OpenVINO 的 AUTO 设备（没有随包复制）：AUTO 会先在
    CPU 上推理、显卡编译好以后再换过去，同一批图前后精度不一样，检测软件不能这样；
  - `"gpu"` 用 `GPU`，`"gpu:<n>"` 用 `GPU.<n>`（Intel 显卡，macOS 和 ARM 上没有）；
  - 设备名合法但本机没有（不在 `ov_core_get_available_devices` 里）返回 `kUnavailable`，其它值（例如 `"cuda:0"`、
    `"npu"`）返回 `kInvalidArgument`。
- `precision`：
  - `"fp32"` 编译时**必须**设置 `INFERENCE_PRECISION_HINT` 为 `f32`，不能用默认值：OpenVINO 在一些硬件上默认用
    更低的精度计算（例如支持 bf16 的 CPU），结果会和 ONNX Runtime 对不上；
  - `"fp16"`：先用 `ov_core_get_property(core, 设备, "OPTIMIZATION_CAPABILITIES")` 查设备是否列出 `FP16`，
    有就设 `f16`，没有返回 `kInvalidArgument`；
  - `"int8"` 和其它值返回 `kInvalidArgument`（INT8 要先量化模型，不在本任务里）。
- 编译时还要设 `PERFORMANCE_HINT` 为 `LATENCY`。用 `ov_core_compile_model_props`（不定参数的
  `ov_core_compile_model` 不好检查），属性名和取值直接写字符串。
- `options` 只看 `openvino.` 开头的键，别的前缀忽略。`openvino.` 开头但不认识的键返回 `kInvalidArgument`。支持两个键：
  - `openvino.num_threads`：整数，≥ 0，0 表示用 OpenVINO 的默认值（`INFERENCE_NUM_THREADS`）。几个工位同时跑时
    每个编译好的模型默认都会用满所有核，可以用它分开；
  - `openvino.cache_dir`：模型缓存目录（`CACHE_DIR`），空字符串表示不缓存（默认）。主要是给显卡用：GPU 第一次
    编译模型要几秒到几十秒。
- 读模型：Windows 上用 `ov_core_read_model_unicode`（`std::filesystem::u8path(p).wstring()`），macOS、Linux
  上用 `ov_core_read_model`（UTF-8）。文件不存在返回 `kNotFound`，不是合法模型返回 `kInvalidArgument`。
  `openvino.cache_dir` 带中文时在 Windows 上能不能用，测试里要验证（见第 5 节）；不能用就在 Windows 上对非 ASCII
  路径返回 `kInvalidArgument` 并写进文档。
- 记下每个输入、输出的名字（`ov_port_get_any_name`）、形状（动态维度记为 -1）和元素类型，供 `inputs()`、
  `outputs()` 和 `infer()` 使用。顺序和模型文件一致。
- 支持的元素类型和 `infer.onnxruntime` 相同：float、double、int8、uint8、int16、uint16、int32、int64、bool。
  模型里有别的类型时返回 `kInvalidArgument`，消息里写明是哪个输入或输出。

### 4. `infer(inputs, outputs)`

- 参数检查和错误码和 `infer.onnxruntime` 完全一样（见 `docs/tasks/015-onnxruntime-backend.md` 第 4 节）。
- 每个实例一个 `ov_infer_request_t`，同步推理（`ov_infer_request_infer`）。
- 输入按模型的类型转换：float 不拷贝，用 `ov_tensor_create_from_host_ptr` 直接包住调用方的数据（OpenVINO 不会
  写输入）；整型先四舍五入再转换；bool 取 `值 != 0`。
- 输出一律转成 float，`*outputs` 调整成 `outputs()` 的个数，按顺序写入名字、形状和数据；用 `assign`、`resize`，
  调用方每次传同一个 vector，容量够时不应再分配内存。
- 每次推理创建、释放的 `ov_tensor_t`、`ov_shape_t` 都要释放，不能泄漏（ASan 会查）。

### 5. 测试

新建 `tests/plugins/test_infer_openvino.cpp`，加在 `tests/CMakeLists.txt` 的 `if(TARGET oi_plugin_infer_openvino)` 里，
用 `PluginLoader` 按路径加载插件。

- 测试模型和 `test_infer_onnxruntime.cpp` 一样在运行时拼 protobuf 字节，写到带中文的临时目录（目录名带随机数，
  同一台机器同时跑几份测试不会互相踩）。把拼模型的小函数挪到 `tests/common/onnx_test_models.h` 两边共用，
  `test_infer_onnxruntime.cpp` 的测试内容不改。
- 要测的：
  - `listBackends()` 里有 `infer.openvino`，优先级 200；`createBackend("auto")` 拿到它；`available()` 为 true；
  - 同时加载两个推理插件时，`createBackend("auto")` 选 `infer.openvino`；
  - 乘法模型（`[N, 3]`，N 动态）N = 1、N = 2 都对；同一个 `outputs` 连续推理两次，`data()` 指针不变；
  - 类型转换模型（int64 → float）；
  - `precision` 为 `"fp32"` 时，编译好的模型上 `INFERENCE_PRECISION_HINT` 读回来是 `f32`
    （`ov_compiled_model_get_property`）；
  - `openvino.cache_dir` 指向带中文的临时目录，同一个模型加载两次，目录里出现缓存文件，两次的结果相同；
  - `load()` 的错误：第二次调用、文件不存在、文件里是随便的字节，`precision` 为 `"int8"`，`device` 为 `"cuda:0"`、
    `"npu"`，`openvino.nope`，`openvino.num_threads` 为 `"abc"` 或 `"-1"`；
  - `onnxruntime.intra_op_threads` 被忽略，`openvino.num_threads` 为 `"2"` 能加载；
  - `infer()` 的错误：`load()` 之前调用，输入个数、名字、元素个数、非动态维度不对。
- `device` 为 `"gpu"`：CI 上没有显卡，本机没有 GPU 时只检查返回 `kUnavailable`。
- 在 `OI_WITH_OPENVINO` 打开时加一个 `oi_cli` 的 CTest，检查列表里有
  `infer.openvino 0.1.0 priority=200 available`，写法照 `oi_cli_list_onnxruntime`。
- 跑一遍 ASan/UBSan（Mac 上 `-fsanitize=address,undefined`），PR 描述里写结果。

### 6. 文档

`docs/ARCHITECTURE.md` 的“推理后端”一节末尾补一段 `infer.openvino`：设备和精度怎么对应、两个选项、
支持的元素类型、运行库放在插件旁边的 `openvino/`，以及 `auto` 为什么只用 CPU。

### 7. 第 2 个 PR：算子的 `device`、`precision` 参数和实测对比

- `detect.rf_detr` 和 `anomaly.dinomaly` 各加两个字符串参数，原样填进 `ModelSpec`：`device`（默认 `"auto"`）、
  `precision`（默认 `"fp32"`）。后端不支持时 `init()` 返回后端给的错误。两个算子现有的测试都用假后端：让假后端
  记下收到的 `ModelSpec`，检查参数原样传过去了；默认值不变，现有流程文件不用改。
- `docs/ARCHITECTURE.md` 里两个算子的参数说明补上这两项，并写明：换成 `gpu` 或 `fp16` 之前，先用金样本对比
  输出偏差（方案文档“部署方式”第 3 条）。
- 在 Mac 上用真实模型对比两个后端（不提交模型和图片）：
  - Dinomaly small（019 用合成图训练的那个）和 RF-DETR Nano、Medium（`~/oi-models/` 里的开发用权重）；
  - 同一个流程只改 `backend` 参数，`oi_cli bench` 各跑至少 100 次（Release），记均值和 p95；
  - 同一批图（至少 10 张）比较输出：缺陷分数最大差 ≤ 1e-3、热力图最大差 ≤ 1e-2；检测框坐标最大差 ≤ 0.5 像素、
    分数最大差 ≤ 1e-3，分数在阈值附近的框以外，两边检出的框一一对应。超出时在 PR 里写出来，先别改阈值。
  - 结果写进 PR 描述和 `docs/ARCHITECTURE.md`（写明是 Mac M2 CPU 上的数）。

## 不做

- NPU、AUTO、MULTI、HETERO 设备，INT8 量化（NNCF），异步推理和多个推理请求，批量推理。
- OpenVINO 的 IR 模型（`.xml`），模型加密，OpenVINO GenAI。
- TensorRT 后端（以后另开任务）。
- 契约文件（AGENTS.md 第 3 节）一律不改。发现契约不够用，在 PR 里写出来。

## 验收

- [ ] Mac 上 `cmake --preset dev -DOI_WITH_ONNXRUNTIME=ON -DOI_WITH_OPENVINO=ON && cmake --build --preset dev && ctest --preset dev` 通过
- [ ] Mac 上 ASan/UBSan 通过
- [ ] CI 全绿：`cpp` 三个平台都打开了 OpenVINO（#74 已经打开）
- [ ] `python3 tools/check_licenses.py` 通过
- [ ] 构建后插件旁边有 `openvino/`，里面是运行库和 LICENSE、三个 third-party-programs 文件
- [ ] 第 2 个 PR 的描述里有 Mac M2 上两个后端的耗时和输出差异
- [ ] （不挡合并）Max 有 Intel CPU 的 Windows 工控机时，用 `oi_cli bench` 对比两个后端；有 Intel 核显时再试
      `device: "gpu"`、`precision: "fp16"`

## 待确认

- 负责人：待 Max 在本任务单 PR 的卡片上确认交给 Antigravity、Claude 审查。
- Antigravity 在 Mac 上只能测 ARM 的 CPU 插件；x86 CPU 和 Intel 核显的速度要等 Max 在 Windows 工控机上测。
