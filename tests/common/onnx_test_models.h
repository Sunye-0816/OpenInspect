// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 最小 ONNX protobuf 拼装工具（只供推理后端插件测试使用，不提交 .onnx，不引入新依赖）。
#pragma once

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace oi {
namespace test_onnx {

using Bytes = std::vector<std::uint8_t>;

constexpr std::int64_t kOnnxFloat = 1;
constexpr std::int64_t kOnnxInt64 = 7;
constexpr std::int64_t kOnnxBool = 9;
constexpr std::int64_t kOnnxFloat16 = 10;
constexpr std::int64_t kAttrTypeInt = 2;

inline void appendVarint(Bytes& out, std::uint64_t v) {
    while (v >= 0x80u) {
        out.push_back(static_cast<std::uint8_t>((v & 0x7Fu) | 0x80u));
        v >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(v));
}

inline void appendTag(Bytes& out, std::uint32_t field, std::uint32_t wire_type) {
    appendVarint(out, (static_cast<std::uint64_t>(field) << 3) | wire_type);
}

inline void appendInt64Field(Bytes& out, std::uint32_t field, std::int64_t v) {
    appendTag(out, field, 0);
    appendVarint(out, static_cast<std::uint64_t>(v));
}

inline void appendBytesField(Bytes& out, std::uint32_t field, const void* data, std::size_t len) {
    appendTag(out, field, 2);
    appendVarint(out, static_cast<std::uint64_t>(len));
    const auto* p = static_cast<const std::uint8_t*>(data);
    out.insert(out.end(), p, p + len);
}

inline void appendStringField(Bytes& out, std::uint32_t field, const std::string& s) {
    appendBytesField(out, field, s.data(), s.size());
}

inline void appendMessageField(Bytes& out, std::uint32_t field, const Bytes& msg) {
    appendBytesField(out, field, msg.data(), msg.size());
}

inline Bytes encodeFloatLE(float v) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return {
        static_cast<std::uint8_t>(bits & 0xFFu),
        static_cast<std::uint8_t>((bits >> 8) & 0xFFu),
        static_cast<std::uint8_t>((bits >> 16) & 0xFFu),
        static_cast<std::uint8_t>((bits >> 24) & 0xFFu),
    };
}

struct DimSpec {
    bool is_dynamic = false;
    std::int64_t value = 0;
    std::string param;

    static DimSpec Static(std::int64_t v) { return {false, v, ""}; }
    static DimSpec Dynamic(std::string p) { return {true, -1, std::move(p)}; }
};

inline Bytes makeTensorValueInfo(const std::string& name, std::int64_t elem_type,
                                 const std::vector<DimSpec>& dims) {
    Bytes shape_proto;
    for (const auto& d : dims) {
        Bytes dim_proto;
        if (d.is_dynamic) {
            appendStringField(dim_proto, 2, d.param);  // Dimension.dim_param
        } else {
            appendInt64Field(dim_proto, 1, d.value);  // Dimension.dim_value
        }
        appendMessageField(shape_proto, 1, dim_proto);  // TensorShapeProto.dim
    }
    Bytes tensor_type;
    appendInt64Field(tensor_type, 1, elem_type);      // TypeProto.Tensor.elem_type
    appendMessageField(tensor_type, 2, shape_proto);  // TypeProto.Tensor.shape

    Bytes type_proto;
    appendMessageField(type_proto, 1, tensor_type);  // TypeProto.tensor_type

    Bytes value_info;
    appendStringField(value_info, 1, name);         // ValueInfoProto.name
    appendMessageField(value_info, 2, type_proto);  // ValueInfoProto.type
    return value_info;
}

inline Bytes makeScalarFloatInitializer(const std::string& name, float value) {
    Bytes tensor;
    appendInt64Field(tensor, 2, kOnnxFloat);  // TensorProto.data_type
    appendStringField(tensor, 8, name);       // TensorProto.name
    const Bytes raw = encodeFloatLE(value);
    appendBytesField(tensor, 9, raw.data(), raw.size());  // TensorProto.raw_data
    return tensor;
}

inline Bytes makeIntAttribute(const std::string& name, std::int64_t value) {
    Bytes attr;
    appendStringField(attr, 1, name);          // AttributeProto.name
    appendInt64Field(attr, 3, value);          // AttributeProto.i
    appendInt64Field(attr, 20, kAttrTypeInt);  // AttributeProto.type = INT
    return attr;
}

inline Bytes makeNode(const std::string& name, const std::string& op_type,
                      const std::vector<std::string>& inputs,
                      const std::vector<std::string>& outputs,
                      const std::vector<Bytes>& attrs = {}) {
    Bytes node;
    for (const auto& in : inputs) appendStringField(node, 1, in);      // NodeProto.input
    for (const auto& out : outputs) appendStringField(node, 2, out);   // NodeProto.output
    appendStringField(node, 3, name);                                  // NodeProto.name
    appendStringField(node, 4, op_type);                               // NodeProto.op_type
    for (const auto& attr : attrs) appendMessageField(node, 5, attr);  // NodeProto.attribute
    return node;
}

inline Bytes makeModel(const std::string& graph_name, const std::vector<Bytes>& nodes,
                       const std::vector<Bytes>& initializers, const std::vector<Bytes>& inputs,
                       const std::vector<Bytes>& outputs) {
    Bytes graph;
    for (const auto& n : nodes) appendMessageField(graph, 1, n);               // GraphProto.node
    appendStringField(graph, 2, graph_name);                                   // GraphProto.name
    for (const auto& init : initializers) appendMessageField(graph, 5, init);  // initializer
    for (const auto& in : inputs) appendMessageField(graph, 11, in);           // GraphProto.input
    for (const auto& out : outputs) appendMessageField(graph, 12, out);        // GraphProto.output

    Bytes opset;
    appendStringField(opset, 1, "");  // OperatorSetIdProto.domain
    appendInt64Field(opset, 2, 17);   // OperatorSetIdProto.version

    Bytes model;
    appendInt64Field(model, 1, 8);        // ModelProto.ir_version
    appendMessageField(model, 7, graph);  // ModelProto.graph
    appendMessageField(model, 8, opset);  // ModelProto.opset_import
    return model;
}

// 乘法模型：y = x * 2，x 和 y 均为 float，形状 [N, 3]。
inline Bytes buildMul2Model() {
    return makeModel(
        "mul2_graph", {makeNode("mul2", "Mul", {"x", "two"}, {"y"})},
        {makeScalarFloatInitializer("two", 2.0f)},
        {makeTensorValueInfo("x", kOnnxFloat, {DimSpec::Dynamic("N"), DimSpec::Static(3)})},
        {makeTensorValueInfo("y", kOnnxFloat, {DimSpec::Dynamic("N"), DimSpec::Static(3)})});
}

// 类型转换模型：int64[2] -> float[2]。
inline Bytes buildCastInt64Model() {
    return makeModel("cast_i64_graph",
                     {makeNode("cast_f32", "Cast", {"n"}, {"m"}, {makeIntAttribute("to", 1)})}, {},
                     {makeTensorValueInfo("n", kOnnxInt64, {DimSpec::Static(2)})},
                     {makeTensorValueInfo("m", kOnnxFloat, {DimSpec::Static(2)})});
}

// 布尔模型：bool[3] -> bool[3]（覆盖 bool 输入与输出转换）。
inline Bytes buildBoolIdentityModel() {
    return makeModel("bool_id_graph", {makeNode("id_bool", "Identity", {"flag"}, {"out_flag"})}, {},
                     {makeTensorValueInfo("flag", kOnnxBool, {DimSpec::Static(3)})},
                     {makeTensorValueInfo("out_flag", kOnnxBool, {DimSpec::Static(3)})});
}

// 不支持的元素类型模型：float16[2] -> float16[2]。
inline Bytes buildFloat16Model() {
    return makeModel("f16_graph", {makeNode("id_f16", "Identity", {"half_in"}, {"half_out"})}, {},
                     {makeTensorValueInfo("half_in", kOnnxFloat16, {DimSpec::Static(2)})},
                     {makeTensorValueInfo("half_out", kOnnxFloat16, {DimSpec::Static(2)})});
}

inline std::string writeBytes(const std::filesystem::path& dir, const std::string& filename,
                              const Bytes& bytes) {
    const std::filesystem::path path = dir / std::filesystem::u8path(filename);
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
    return path.u8string();
}

// 生成带时间戳和随机数的唯一临时目录名，避免并发跑多份测试互相覆盖。
inline std::filesystem::path makeUniqueTempDir(const std::string& prefix_utf8) {
    std::random_device rd;
    const auto now =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::uint64_t seed =
        now ^ (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
    std::mt19937_64 rng(seed);
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(16) << rng();
    const std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                      std::filesystem::u8path(prefix_utf8 + "_" + oss.str());
    std::filesystem::create_directories(dir);
    return dir;
}

}  // namespace test_onnx
}  // namespace oi
