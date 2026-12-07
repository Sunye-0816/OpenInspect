# 核心框架说明

## 组成

| 头文件 | 作用 |
|---|---|
| `oi/types.h` | `Image`、`Region`、`Pose2D`、`Detection`、`Measurement`、`AnomalyResult`，以及能放进 `Context` 的 `Value` |
| `oi/context.h` | 一次检测内的共享键值表，键名 `<节点ID>.<端口名>` |
| `oi/operator.h` | `IOperator`：`info()` 声明名称、版本、许可证、端口、参数；`init()` 加载；`run()` 执行 |
| `oi/inference.h` | `IInferenceBackend`：TensorRT / OpenVINO / ONNX Runtime 插件实现它 |
| `oi/registry.h` | 算子注册表；`add()` 时检查许可证 |
| `oi/plugin_api.h` | 插件导出的两个 C 符号和 ABI 版本号 |
| `oi/plugin_loader.h` | 跨平台加载 `.dll/.dylib/.so` |
| `oi/license_policy.h` | SPDX 许可证判定 |

## 插件加载流程

1. `PluginLoader::loadDirectory()` 扫描目录中名为 `oi_plugin_*` 的动态库。
2. 调用 `oi_plugin_abi_version()`，与宿主的 `OI_PLUGIN_ABI_VERSION` 不一致就拒绝。
3. 调用 `oi_register_plugin()`，插件在里面对每个算子调用 `Registry::add()`。
4. `Registry::add()` 读取 `info().license`，不允许闭源商用的许可证直接拒绝（`kPermissionDenied`）。

插件必须用和宿主相同的编译器、相同版本的 OpenInspect 编译（接口是 C++ 类，不是纯 C ABI）。

## 为什么核心不依赖 OpenCV

插件可能各自依赖不同版本的 OpenCV 或推理运行时；核心只用标准库，就不会把任何第三方版本强加给插件，
也让闭源商用版的发行包更容易做许可证清单。

需要 OpenCV 的插件通过 `plugins/common/include/oi/cv_bridge.h` 在 `oi::Image` 和 `cv::Mat` 之间转换，两个方向都不拷贝像素：
`toMat()` 返回指向原图的视图，`fromMat()` 让 `oi::Image` 持有 `cv::Mat` 的引用。
按路径读写图片文件用 `oi/cv_imgio.h`：先用 `std::filesystem` 读写字节再编解码，Windows 上的中文路径也能用。

需要随源码一起编译的第三方代码（例如 shape_based_matching）放在 `third_party/<名称>/`，用
`cmake/OiThirdParty.cmake` 里的 `oi_add_third_party_library` 编译成静态库再链接进插件：它关闭第三方代码的警告，
并把头文件作为系统头文件导出，这样本项目自己的代码仍然按警告即错误编译。需要 Eigen 的代码链接 `oi::eigen`。

## 待定（后续任务单）

- 流程图（DAG）的 JSON 格式和执行器
- Python 插件宿主（pybind11 嵌入式解释器）
- 标定数据存储（`Image::calibration_id` 指向的内容）
- 图形界面技术选型
