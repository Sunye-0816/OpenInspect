// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 按推理后端插件的做法使用 OpenVINO：只用 C 接口，按完整路径加载 openvino/ 目录里的 C 运行库，
// 用 oi::findSymbol 取函数。检查版本、CPU 设备，再把一个小 ONNX 模型（Y = Relu(X)）写到中文目录里，
// 读进来在 CPU 上推理一次：这一步会加载 ONNX 前端、CPU 插件和
// oneTBB，依赖的动态库缺了或放错地方时就会失败。 退出码 = 失败的检查数。
#include <openvino/c/openvino.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

#include "oi/platform.h"

namespace fs = std::filesystem;

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// 用到的 C 接口函数：类型取自头文件里的声明，运行时按名字在 C 运行库里查找，不在链接时依赖
// OpenVINO。
struct OvApi {
    decltype(&ov_get_openvino_version) get_openvino_version = nullptr;
    decltype(&ov_version_free) version_free = nullptr;
    decltype(&ov_get_last_err_msg) get_last_err_msg = nullptr;
    decltype(&ov_core_create) core_create = nullptr;
    decltype(&ov_core_free) core_free = nullptr;
    decltype(&ov_core_get_available_devices) core_get_available_devices = nullptr;
    decltype(&ov_available_devices_free) available_devices_free = nullptr;
#if defined(_WIN32)
    // Windows 上 char* 路径不是 UTF-8，中文路径要用宽字符版本。
    decltype(&ov_core_read_model_unicode) core_read_model = nullptr;
#else
    decltype(&ov_core_read_model) core_read_model = nullptr;
#endif
    decltype(&ov_model_free) model_free = nullptr;
    decltype(&ov_core_compile_model_props) core_compile_model_props = nullptr;
    decltype(&ov_compiled_model_free) compiled_model_free = nullptr;
    decltype(&ov_compiled_model_create_infer_request) create_infer_request = nullptr;
    decltype(&ov_infer_request_free) infer_request_free = nullptr;
    decltype(&ov_infer_request_set_input_tensor_by_index) set_input_tensor_by_index = nullptr;
    decltype(&ov_infer_request_infer) infer = nullptr;
    decltype(&ov_infer_request_get_output_tensor_by_index) get_output_tensor_by_index = nullptr;
    decltype(&ov_shape_create) shape_create = nullptr;
    decltype(&ov_shape_free) shape_free = nullptr;
    decltype(&ov_tensor_create_from_host_ptr) tensor_create_from_host_ptr = nullptr;
    decltype(&ov_tensor_free) tensor_free = nullptr;
    decltype(&ov_tensor_get_shape) tensor_get_shape = nullptr;
    decltype(&ov_tensor_data) tensor_data = nullptr;
};

template <typename Fn>
bool resolve(void* handle, const char* name, Fn* fn) {
    *fn = reinterpret_cast<Fn>(oi::findSymbol(handle, name));
    if (*fn == nullptr) std::cerr << "symbol not found: " << name << "\n";
    return *fn != nullptr;
}

bool resolveAll(void* h, OvApi* a) {
    bool ok = true;
    ok &= resolve(h, "ov_get_openvino_version", &a->get_openvino_version);
    ok &= resolve(h, "ov_version_free", &a->version_free);
    ok &= resolve(h, "ov_get_last_err_msg", &a->get_last_err_msg);
    ok &= resolve(h, "ov_core_create", &a->core_create);
    ok &= resolve(h, "ov_core_free", &a->core_free);
    ok &= resolve(h, "ov_core_get_available_devices", &a->core_get_available_devices);
    ok &= resolve(h, "ov_available_devices_free", &a->available_devices_free);
#if defined(_WIN32)
    ok &= resolve(h, "ov_core_read_model_unicode", &a->core_read_model);
#else
    ok &= resolve(h, "ov_core_read_model", &a->core_read_model);
#endif
    ok &= resolve(h, "ov_model_free", &a->model_free);
    ok &= resolve(h, "ov_core_compile_model_props", &a->core_compile_model_props);
    ok &= resolve(h, "ov_compiled_model_free", &a->compiled_model_free);
    ok &= resolve(h, "ov_compiled_model_create_infer_request", &a->create_infer_request);
    ok &= resolve(h, "ov_infer_request_free", &a->infer_request_free);
    ok &= resolve(h, "ov_infer_request_set_input_tensor_by_index", &a->set_input_tensor_by_index);
    ok &= resolve(h, "ov_infer_request_infer", &a->infer);
    ok &= resolve(h, "ov_infer_request_get_output_tensor_by_index", &a->get_output_tensor_by_index);
    ok &= resolve(h, "ov_shape_create", &a->shape_create);
    ok &= resolve(h, "ov_shape_free", &a->shape_free);
    ok &= resolve(h, "ov_tensor_create_from_host_ptr", &a->tensor_create_from_host_ptr);
    ok &= resolve(h, "ov_tensor_free", &a->tensor_free);
    ok &= resolve(h, "ov_tensor_get_shape", &a->tensor_get_shape);
    ok &= resolve(h, "ov_tensor_data", &a->tensor_data);
    return ok;
}

// ov_status_e 转成 bool；失败时打印 OpenVINO 记下的错误信息。
bool ovOk(const OvApi& api, ov_status_e status, const char* what) {
    if (status == OK) return true;
    const char* msg = api.get_last_err_msg();
    std::cerr << what << " failed (" << static_cast<int>(status) << "): " << (msg ? msg : "")
              << "\n";
    return false;
}

// ---- 拼一个最小的 ONNX 模型（protobuf 编码）：Y = Relu(X)，X、Y 都是 float [1, 4]，opset 17 ----
using Bytes = std::string;

void appendVarint(Bytes& out, std::uint64_t v) {
    while (v >= 0x80) {
        out.push_back(static_cast<char>((v & 0x7f) | 0x80));
        v >>= 7;
    }
    out.push_back(static_cast<char>(v));
}
void appendVarintField(Bytes& out, std::uint32_t field, std::uint64_t v) {
    appendVarint(out, (static_cast<std::uint64_t>(field) << 3) | 0);
    appendVarint(out, v);
}
void appendBytesField(Bytes& out, std::uint32_t field, const Bytes& bytes) {
    appendVarint(out, (static_cast<std::uint64_t>(field) << 3) | 2);
    appendVarint(out, bytes.size());
    out += bytes;
}

Bytes floatValueInfo(const std::string& name) {
    Bytes shape;  // TensorShapeProto { dim { dim_value: 1 } dim { dim_value: 4 } }
    for (std::uint64_t d : {1u, 4u}) {
        Bytes dim;
        appendVarintField(dim, 1, d);
        appendBytesField(shape, 1, dim);
    }
    Bytes tensor_type;  // TypeProto.Tensor { elem_type: FLOAT, shape }
    appendVarintField(tensor_type, 1, 1);
    appendBytesField(tensor_type, 2, shape);
    Bytes type;  // TypeProto { tensor_type }
    appendBytesField(type, 1, tensor_type);
    Bytes info;  // ValueInfoProto { name, type }
    appendBytesField(info, 1, name);
    appendBytesField(info, 2, type);
    return info;
}

Bytes reluModel() {
    Bytes node;  // NodeProto { input: "X", output: "Y", op_type: "Relu" }
    appendBytesField(node, 1, "X");
    appendBytesField(node, 2, "Y");
    appendBytesField(node, 4, "Relu");
    Bytes graph;  // GraphProto { node, name, input, output }
    appendBytesField(graph, 1, node);
    appendBytesField(graph, 2, "relu");
    appendBytesField(graph, 11, floatValueInfo("X"));
    appendBytesField(graph, 12, floatValueInfo("Y"));
    Bytes opset;  // OperatorSetIdProto { domain: "", version: 17 }
    appendBytesField(opset, 1, "");
    appendVarintField(opset, 2, 17);
    Bytes model;  // ModelProto { ir_version: 8, graph, opset_import }
    appendVarintField(model, 1, 8);
    appendBytesField(model, 7, graph);
    appendBytesField(model, 8, opset);
    return model;
}

void testRuntime() {
    // 动态库和要随它分发的许可证文件都复制到了 openvino/ 目录。
    const fs::path dir = fs::u8path(OI_TEST_OPENVINO_DIR);
    const fs::path library = dir / OI_OPENVINO_C_LIBRARY_NAME;
    for (const char* name :
         {"LICENSE", "runtime-third-party-programs.txt", "onednn_third-party-programs.txt",
          "onetbb_third-party-programs.txt"}) {
        CHECK(fs::exists(dir / name));
    }

    void* handle = nullptr;
    const oi::Status st = oi::loadLibrary(library.u8string(), &handle);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok() && handle != nullptr);
    if (handle == nullptr) return;

    OvApi api;
    const bool resolved = resolveAll(handle, &api);
    CHECK(resolved);
    if (!resolved) return;
    // 用的是 openvino/ 目录里这一份，不是系统路径里的同名库。
    std::error_code ec;
    CHECK(fs::equivalent(fs::u8path(oi::modulePath(oi::findSymbol(handle, "ov_core_create"))),
                         library, ec) &&
          !ec);

    ov_version_t version{};
    CHECK(ovOk(api, api.get_openvino_version(&version), "ov_get_openvino_version"));
    if (version.buildNumber != nullptr) {
        // buildNumber 形如 "2026.5.0-23836-<提交号>"。
        const std::string build = version.buildNumber;
        std::cout << "OpenVINO " << build << "\n";
        CHECK(build.rfind(std::string(OI_OPENVINO_VERSION) + "-", 0) == 0);
        api.version_free(&version);
    }

    ov_core_t* core = nullptr;
    CHECK(ovOk(api, api.core_create(&core), "ov_core_create"));
    if (core == nullptr) return;

    ov_available_devices_t devices{};
    CHECK(
        ovOk(api, api.core_get_available_devices(core, &devices), "ov_core_get_available_devices"));
    bool has_cpu = false;
    for (std::size_t i = 0; i < devices.size; ++i) {
        std::cout << "device: " << devices.devices[i] << "\n";
        if (std::string(devices.devices[i]) == "CPU") has_cpu = true;
    }
    CHECK(has_cpu);
    api.available_devices_free(&devices);

    // 模型写到带中文的临时目录里。
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp =
        fs::temp_directory_path() / fs::u8path("oi_openvino测试_" + std::to_string(nonce));
    fs::create_directories(tmp);
    const fs::path model_path = tmp / fs::u8path("模型.onnx");
    {
        const Bytes bytes = reluModel();
        std::ofstream out(model_path, std::ios::binary);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }

    ov_model_t* model = nullptr;
#if defined(_WIN32)
    CHECK(ovOk(api, api.core_read_model(core, model_path.wstring().c_str(), nullptr, &model),
               "ov_core_read_model_unicode"));
#else
    CHECK(ovOk(api, api.core_read_model(core, model_path.u8string().c_str(), nullptr, &model),
               "ov_core_read_model"));
#endif
    ov_compiled_model_t* compiled = nullptr;
    if (model != nullptr) {
        CHECK(ovOk(api, api.core_compile_model_props(core, model, "CPU", 0, nullptr, &compiled),
                   "ov_core_compile_model_props"));
    }
    ov_infer_request_t* request = nullptr;
    if (compiled != nullptr) {
        CHECK(ovOk(api, api.create_infer_request(compiled, &request),
                   "ov_compiled_model_create_infer_request"));
    }
    if (request != nullptr) {
        float input[4] = {-1.0f, 0.0f, 2.0f, -3.5f};
        const int64_t dims[2] = {1, 4};
        ov_shape_t shape{};
        ov_tensor_t* in_tensor = nullptr;
        CHECK(ovOk(api, api.shape_create(2, dims, &shape), "ov_shape_create"));
        CHECK(ovOk(api, api.tensor_create_from_host_ptr(F32, shape, input, &in_tensor),
                   "ov_tensor_create_from_host_ptr"));
        api.shape_free(&shape);
        if (in_tensor != nullptr) {
            CHECK(ovOk(api, api.set_input_tensor_by_index(request, 0, in_tensor),
                       "ov_infer_request_set_input_tensor_by_index"));
            CHECK(ovOk(api, api.infer(request), "ov_infer_request_infer"));
            ov_tensor_t* out_tensor = nullptr;
            CHECK(ovOk(api, api.get_output_tensor_by_index(request, 0, &out_tensor),
                       "ov_infer_request_get_output_tensor_by_index"));
            if (out_tensor != nullptr) {
                ov_shape_t out_shape{};
                CHECK(
                    ovOk(api, api.tensor_get_shape(out_tensor, &out_shape), "ov_tensor_get_shape"));
                CHECK(out_shape.rank == 2 && out_shape.dims != nullptr && out_shape.dims[0] == 1 &&
                      out_shape.dims[1] == 4);
                api.shape_free(&out_shape);
                void* data = nullptr;
                CHECK(ovOk(api, api.tensor_data(out_tensor, &data), "ov_tensor_data"));
                if (data != nullptr) {
                    float out[4] = {};
                    std::memcpy(out, data, sizeof(out));
                    CHECK(out[0] == 0.0f && out[1] == 0.0f && out[2] == 2.0f && out[3] == 0.0f);
                }
                api.tensor_free(out_tensor);
            }
            api.tensor_free(in_tensor);
        }
        api.infer_request_free(request);
    }
    if (compiled != nullptr) api.compiled_model_free(compiled);
    if (model != nullptr) api.model_free(model);
    api.core_free(core);
    fs::remove_all(tmp, ec);
}

}  // namespace

int main() {
    testRuntime();
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
