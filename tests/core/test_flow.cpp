// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程（oi/flow.h）的测试。退出码 = 失败的检查数。
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "oi/flow.h"
#include "oi/plugin_loader.h"

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

// ---------- 测试用的算子 ----------

oi::OperatorInfo baseInfo(const char* name) {
    oi::OperatorInfo i;
    i.name = name;
    i.version = "0.0.1";
    i.license = "Apache-2.0";
    return i;
}

// 没有输入，输出参数 value。
class ConstIntOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        auto i = baseInfo("test.const_int");
        i.outputs = {{"value", "std::int64_t"}};
        i.params = {{"value", "", std::int64_t{0}, 0, 0}};
        return i;
    }
    oi::Status init(const oi::Params& p) override {
        auto it = p.find("value");
        if (it != p.end()) value_ = std::get<std::int64_t>(it->second);
        return oi::Status::Ok();
    }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>&,
                   const std::vector<std::string>& out) override {
        ctx.set(out[0], value_);
        return oi::Status::Ok();
    }

private:
    std::int64_t value_ = 0;
};

class AddOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        auto i = baseInfo("test.add");
        i.inputs = {{"a", "std::int64_t"}, {"b", "std::int64_t"}};
        i.outputs = {{"sum", "std::int64_t"}};
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        ctx.set(out[0], *ctx.get<std::int64_t>(in[0]) + *ctx.get<std::int64_t>(in[1]));
        return oi::Status::Ok();
    }
};

// y = x * factor；factor 是带范围的浮点参数。
class ScaleOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        auto i = baseInfo("test.scale");
        i.inputs = {{"x", "std::int64_t"}};
        i.outputs = {{"y", "double"}};
        i.params = {{"factor", "", 1.0, 0.0, 10.0}, {"count", "", std::int64_t{1}, 1, 5}};
        return i;
    }
    oi::Status init(const oi::Params& p) override {
        auto it = p.find("factor");
        if (it != p.end()) factor_ = std::get<double>(it->second);
        return oi::Status::Ok();
    }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        ctx.set(out[0], static_cast<double>(*ctx.get<std::int64_t>(in[0])) * factor_);
        return oi::Status::Ok();
    }

private:
    double factor_ = 1.0;
};

// 把字符串参数原样输出，用来检查 _path 参数的解析和可选值。
class StringsOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        auto i = baseInfo("test.strings");
        i.outputs = {{"path", "std::string"}, {"label", "std::string"}, {"mode", "std::string"}};
        i.params = {
            {"template_path", "", std::string{}, 0, 0},
            {"label", "", std::string{}, 0, 0},
            {"enabled", "", true, 0, 0},
            {"mode", "", std::string("fast"), 0, 0, "模式", "", {{"fast", "快"}, {"fine"}}}};
        return i;
    }
    oi::Status init(const oi::Params& p) override {
        if (p.count("template_path")) path_ = std::get<std::string>(p.at("template_path"));
        if (p.count("label")) label_ = std::get<std::string>(p.at("label"));
        if (p.count("mode")) mode_ = std::get<std::string>(p.at("mode"));
        return oi::Status::Ok();
    }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>&,
                   const std::vector<std::string>& out) override {
        ctx.set(out[0], path_);
        ctx.set(out[1], label_);
        ctx.set(out[2], mode_);
        return oi::Status::Ok();
    }

private:
    std::string path_;
    std::string label_;
    std::string mode_ = "fast";
};

class ImageMeanOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        auto i = baseInfo("test.image_mean");
        i.inputs = {{"image", "Image"}};
        i.outputs = {{"mean", "double"}};
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>&,
                   const std::vector<std::string>& out) override {
        ctx.set(out[0], 0.0);
        return oi::Status::Ok();
    }
};

// 行为异常的算子：mode 参数决定怎么出错。
class FaultyOp : public oi::IOperator {
public:
    static int runs;
    oi::OperatorInfo info() const override {
        auto i = baseInfo("test.faulty");
        i.inputs = {{"x", "std::int64_t"}};
        i.outputs = {{"y", "std::int64_t"}};
        i.params = {{"mode", "", std::string("ok"), 0, 0}};
        return i;
    }
    oi::Status init(const oi::Params& p) override {
        if (p.count("mode")) mode_ = std::get<std::string>(p.at("mode"));
        if (mode_ == "init_fail") return {oi::StatusCode::kNotFound, "template missing"};
        return oi::Status::Ok();
    }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>&,
                   const std::vector<std::string>& out) override {
        ++runs;
        if (mode_ == "fail") return {oi::StatusCode::kInternal, "boom"};
        if (mode_ == "throw") throw std::runtime_error("kaboom");
        if (mode_ == "wrong_type") ctx.set(out[0], 1.5);
        if (mode_ == "ok") ctx.set(out[0], std::int64_t{7});
        return oi::Status::Ok();  // "silent" 什么也不写
    }

private:
    std::string mode_ = "ok";
};
int FaultyOp::runs = 0;

// 假的推理后端：y = 2x。
class DoubleBackend : public oi::IInferenceBackend {
public:
    oi::BackendInfo info() const override {
        oi::BackendInfo i;
        i.name = "infer.double";
        i.version = "0.0.1";
        i.license = "Apache-2.0";
        i.priority = 100;
        return i;
    }
    bool available() const override { return true; }
    oi::Status load(const oi::ModelSpec& spec) override {
        if (loaded_) return {oi::StatusCode::kFailedPrecondition, "model already loaded"};
        if (spec.onnx_path.empty()) return {oi::StatusCode::kInvalidArgument, "no model path"};
        loaded_ = true;
        return oi::Status::Ok();
    }
    std::vector<oi::TensorDesc> inputs() const override {
        if (!loaded_) return {};
        return {{"x", {-1}}};
    }
    std::vector<oi::TensorDesc> outputs() const override {
        if (!loaded_) return {};
        return {{"y", {-1}}};
    }
    oi::Status infer(const std::vector<oi::Tensor>& in, std::vector<oi::Tensor>* out) override {
        if (!loaded_) return {oi::StatusCode::kFailedPrecondition, "no model loaded"};
        if (in.size() != 1 || out == nullptr) return {oi::StatusCode::kInvalidArgument, "bad call"};
        out->resize(1);
        oi::Tensor& y = (*out)[0];
        y.name = "y";
        y.shape = in[0].shape;
        y.data.resize(in[0].data.size());
        for (std::size_t k = 0; k < y.data.size(); ++k) y.data[k] = in[0].data[k] * 2.0f;
        return oi::Status::Ok();
    }

private:
    bool loaded_ = false;
};

std::unique_ptr<oi::IInferenceBackend> makeDoubleBackend() {
    return std::make_unique<DoubleBackend>();
}

// 用推理后端的算子：在 setHost() 里记下注册表，init() 里创建后端并加载模型，之后不再用注册表。
class InferOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        auto i = baseInfo("test.infer");
        i.inputs = {{"x", "double"}};
        i.outputs = {{"y", "double"}};
        i.params = {{"backend", "", std::string("auto"), 0, 0}};
        return i;
    }
    void setHost(const oi::HostServices& host) override { registry_ = host.registry; }
    oi::Status init(const oi::Params& p) override {
        const oi::Registry* registry = registry_;
        registry_ = nullptr;  // 注册表只保证在 init() 返回之前有效
        if (registry == nullptr) {
            return {oi::StatusCode::kFailedPrecondition, "no host registry"};
        }
        std::string name = "auto";
        if (p.count("backend")) name = std::get<std::string>(p.at("backend"));
        oi::Status st = registry->createBackend(name, &backend_);
        if (!st.ok()) return st;
        oi::ModelSpec spec;
        spec.onnx_path = "double.onnx";
        return backend_->load(spec);
    }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        inputs_.resize(1);
        inputs_[0].shape = {1};
        inputs_[0].data.assign(1, static_cast<float>(*ctx.get<double>(in[0])));
        oi::Status st = backend_->infer(inputs_, &outputs_);
        if (!st.ok()) return st;
        ctx.set(out[0], static_cast<double>(outputs_.at(0).data.at(0)));
        return oi::Status::Ok();
    }

private:
    const oi::Registry* registry_ = nullptr;
    std::unique_ptr<oi::IInferenceBackend> backend_;
    std::vector<oi::Tensor> inputs_;
    std::vector<oi::Tensor> outputs_;
};

// 加载很慢的算子：模型没换时和同一个节点原来的实例共用（HostServices::previous）。
// total 是跑过几次的累计，只在实例里，用来看出换没换实例。
class ModelOp : public oi::IOperator {
public:
    static std::atomic<int> model_loads;
    static std::atomic<int> inits;

    oi::OperatorInfo info() const override {
        auto i = baseInfo("test.model");
        i.outputs = {{"above", "bool"}, {"total", "std::int64_t"}};
        i.params = {{"model_path", "", std::string("a.onnx"), 0, 0},
                    {"threshold", "", 0.5, 0.0, 1.0}};
        i.params[0].needs_stop = true;
        return i;
    }
    void setHost(const oi::HostServices& host) override { previous_ = host.previous; }
    oi::Status init(const oi::Params& p) override {
        ++inits;
        const auto* previous = dynamic_cast<const ModelOp*>(previous_);
        previous_ = nullptr;
        std::string path = "a.onnx";
        if (p.count("model_path")) path = std::get<std::string>(p.at("model_path"));
        if (p.count("threshold")) threshold_ = std::get<double>(p.at("threshold"));
        if (threshold_ == 0.0) return {oi::StatusCode::kInvalidArgument, "threshold must not be 0"};
        if (previous != nullptr && previous->path_ == path) {
            model_ = previous->model_;
        } else {
            ++model_loads;
            model_ = std::make_shared<const double>(0.6);  // 这个“模型”总是给 0.6 分
        }
        path_ = path;
        return oi::Status::Ok();
    }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>&,
                   const std::vector<std::string>& out) override {
        ctx.set(out[0], *model_ > threshold_);
        ctx.set(out[1], ++total_);
        return oi::Status::Ok();
    }

private:
    const oi::IOperator* previous_ = nullptr;
    std::string path_;
    std::shared_ptr<const double> model_;
    double threshold_ = 0.5;
    std::int64_t total_ = 0;
};
std::atomic<int> ModelOp::model_loads{0};
std::atomic<int> ModelOp::inits{0};

template <typename T>
std::unique_ptr<oi::IOperator> make() {
    return std::make_unique<T>();
}

// 登记好上面这些算子的注册表。
struct TestRegistry : oi::Registry {
    TestRegistry() {
        CHECK(add(&make<ConstIntOp>).ok());
        CHECK(add(&make<AddOp>).ok());
        CHECK(add(&make<ScaleOp>).ok());
        CHECK(add(&make<StringsOp>).ok());
        CHECK(add(&make<ImageMeanOp>).ok());
        CHECK(add(&make<FaultyOp>).ok());
        CHECK(add(&make<InferOp>).ok());
        CHECK(add(&make<ModelOp>).ok());
    }
};

// 拼一个流程 JSON：extra 是写在 "nodes" 前面的其它顶层键（带结尾逗号）。
std::string flowJson(const std::string& nodes, const std::string& extra = "") {
    return R"({"format": "openinspect.flow", "version": 1, )" + extra + R"("nodes": [)" + nodes +
           "]}";
}

const char* kConstA = R"({"id": "a", "op": "test.const_int", "params": {"value": 2}})";
const char* kConstB = R"({"id": "b", "op": "test.const_int", "params": {"value": 3}})";
const char* kSum = R"({"id": "sum", "op": "test.add", "inputs": {"a": "a.value", "b": "b.value"}})";

// 加载应失败，且错误信息包含 expected。
void expectLoadError(const oi::Registry& reg, const std::string& json, const std::string& expected,
                     oi::StatusCode code = oi::StatusCode::kInvalidArgument) {
    std::unique_ptr<oi::Flow> flow;
    const oi::Status st = oi::Flow::fromJson(json, reg, &flow);
    CHECK(!st.ok());
    CHECK(st.code() == code);
    CHECK(flow == nullptr);
    if (!contains(st.message(), expected)) {
        ++g_failures;
        std::cerr << "expected error containing [" << expected << "], got [" << st.message()
                  << "]\n";
    }
}

// ---------- 流程 ----------

void testTopologicalOrderAndRun() {
    const TestRegistry reg;
    std::unique_ptr<oi::Flow> flow;
    // 故意把 sum 写在最前面：执行顺序应是 a、b、sum。
    oi::Status st = oi::Flow::fromJson(
        flowJson(std::string(kSum) + "," + kConstA + "," + kConstB, R"("name": "加法", )"), reg,
        &flow);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok());
    if (!flow) return;
    CHECK(flow->name() == "加法");
    CHECK((flow->executionOrder() == std::vector<std::string>{"a", "b", "sum"}));
    CHECK((flow->outputs() == std::vector<std::string>{"a.value", "b.value", "sum.sum"}));

    oi::Context ctx;
    oi::FlowRunReport report;
    CHECK(flow->run(ctx, &report).ok());
    CHECK(ctx.get<std::int64_t>("sum.sum") != nullptr && *ctx.get<std::int64_t>("sum.sum") == 5);
    CHECK(report.nodes.size() == 3);
    CHECK(report.nodes.size() == 3 && report.nodes[2].node_id == "sum" &&
          report.nodes[2].op == "test.add" && report.nodes[2].status.ok());
    CHECK(report.total_ms >= 0.0);

    // 声明了 outputs 时只给出声明的键。
    CHECK(oi::Flow::fromJson(flowJson(std::string(kConstA) + "," + kConstB + "," + kSum,
                                      R"("outputs": ["sum.sum"], )"),
                             reg, &flow)
              .ok());
    CHECK(flow && (flow->outputs() == std::vector<std::string>{"sum.sum"}));
}

void testFlowInputsAndParams() {
    const TestRegistry reg;
    const std::string inputs = R"("inputs": [{"name": "x", "type": "std::int64_t"}], )";
    std::unique_ptr<oi::Flow> flow;
    // 浮点参数可以写成整数。
    CHECK(oi::Flow::fromJson(flowJson(R"({"id": "s", "op": "test.scale", "params": {"factor": 2},
                                          "inputs": {"x": "input.x"}})",
                                      inputs),
                             reg, &flow)
              .ok());
    if (!flow) return;
    CHECK(flow->inputs().size() == 1 && flow->inputs()[0].type == "std::int64_t");

    oi::Context ctx;
    oi::Status st = flow->run(ctx);
    CHECK(st.code() == oi::StatusCode::kNotFound && contains(st.message(), "input.x"));
    ctx.set("input.x", 1.5);
    st = flow->run(ctx);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument && contains(st.message(), "is double"));
    ctx.set("input.x", std::int64_t{4});
    CHECK(flow->run(ctx).ok());
    CHECK(ctx.get<double>("s.y") != nullptr && *ctx.get<double>("s.y") == 8.0);

    const std::string scale = R"({"id": "s", "op": "test.scale", "inputs": {"x": "input.x"}, )";
    expectLoadError(reg, flowJson(scale + R"("params": {"count": 1.5}})", inputs),
                    "parameter \"count\" must be an integer");
    expectLoadError(reg, flowJson(scale + R"("params": {"factor": 20}})", inputs),
                    "must be between 0 and 10");
    expectLoadError(reg, flowJson(scale + R"("params": {"factor": "2"}})", inputs),
                    "must be a number");
    expectLoadError(reg, flowJson(scale + R"("params": {"facter": 2}})", inputs),
                    "has no parameter \"facter\"");
    expectLoadError(reg, flowJson(R"({"id": "t", "op": "test.strings", "params": {"enabled": 1}})"),
                    "must be true or false");
}

// 声明了可选值（ParamDef::choices）的字符串参数只能取其中之一。
void testChoiceParams() {
    const TestRegistry reg;
    std::unique_ptr<oi::Flow> flow;
    CHECK(oi::Flow::fromJson(
              flowJson(R"({"id": "t", "op": "test.strings", "params": {"mode": "fine"}})"), reg,
              &flow)
              .ok());
    oi::Context ctx;
    CHECK(flow && flow->run(ctx).ok());
    CHECK(ctx.get<std::string>("t.mode") && *ctx.get<std::string>("t.mode") == "fine");

    expectLoadError(reg,
                    flowJson(R"({"id": "t", "op": "test.strings", "params": {"mode": "Fine"}})"),
                    "node \"t\" parameter \"mode\" must be one of \"fast\", \"fine\"");
    expectLoadError(reg, flowJson(R"({"id": "t", "op": "test.strings", "params": {"mode": 1}})"),
                    "parameter \"mode\" must be a string");

    // 注册表里能看到给界面用的信息。
    for (const oi::OperatorInfo& info : reg.list()) {
        if (info.name != "test.strings") continue;
        const oi::ParamDef& mode = info.params.back();
        CHECK(mode.label == "模式" && mode.unit.empty() && !mode.advanced);
        CHECK(mode.choices.size() == 2 && mode.choices[0].label == "快" &&
              mode.choices[1].value == "fine" && mode.choices[1].label.empty());
        CHECK(info.label.empty() && !info.side_effects && info.outputs[0].label.empty());
    }
}

void testPathParams() {
    const TestRegistry reg;
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() / fs::u8path("oi_流程测试");
    const fs::path absolute = base / "abs.png";
    const std::string json = flowJson(
        R"({"id": "t", "op": "test.strings", "params": {"template_path": "模板/零件.png", "label": "rel/x"}},
           {"id": "u", "op": "test.strings", "params": {"template_path": ")" +
        absolute.generic_u8string() + R"("}})");

    std::unique_ptr<oi::Flow> flow;
    CHECK(oi::Flow::fromJson(json, reg, &flow, base.u8string()).ok());
    if (!flow) return;
    CHECK(flow->partIdFrom().empty());
    oi::Context ctx;
    CHECK(flow->run(ctx).ok());
    const std::string expected = (base / fs::u8path("模板/零件.png")).lexically_normal().u8string();
    CHECK(ctx.get<std::string>("t.path") && *ctx.get<std::string>("t.path") == expected);
    CHECK(ctx.get<std::string>("t.label") && *ctx.get<std::string>("t.label") == "rel/x");
    CHECK(ctx.get<std::string>("u.path") &&
          fs::u8path(*ctx.get<std::string>("u.path")) == fs::u8path(absolute.generic_u8string()));

    // 工件编号取自一个字符串输出，它不必在 outputs 里。
    CHECK(oi::Flow::fromJson(flowJson(R"({"id": "t", "op": "test.strings"})",
                                      R"("part_id_from": "t.label", "outputs": [], )"),
                             reg, &flow)
              .ok());
    CHECK(flow && flow->partIdFrom() == "t.label" && flow->outputs().empty());

    // 从中文目录里的文件加载：相对路径按文件所在目录解析。
    std::error_code ec;
    fs::create_directories(base, ec);
    const fs::path file = base / fs::u8path("流程.json");
    {
        std::ofstream out(file, std::ios::binary);
        out << json;
    }
    CHECK(oi::Flow::fromFile(file.u8string(), reg, &flow).ok());
    oi::Context ctx2;
    CHECK(flow && flow->run(ctx2).ok());
    CHECK(ctx2.get<std::string>("t.path") && *ctx2.get<std::string>("t.path") == expected);

    std::unique_ptr<oi::Flow> missing;
    const oi::Status st = oi::Flow::fromFile((base / "nope.json").u8string(), reg, &missing);
    CHECK(st.code() == oi::StatusCode::kNotFound && missing == nullptr);
    {
        std::ofstream out(file, std::ios::binary);
        out << "{\"format\": ";
    }
    const oi::Status bad = oi::Flow::fromFile(file.u8string(), reg, &missing);
    CHECK(!bad.ok() && contains(bad.message(), "流程.json: line 1"));
    fs::remove_all(base, ec);
}

void testLoadErrors() {
    const TestRegistry reg;
    const std::string ab = std::string(kConstA) + "," + kConstB + ",";
    expectLoadError(reg, "{\"format\": ", "line 1");
    expectLoadError(reg, R"({"version": 1, "nodes": []})", "\"format\" must be");
    expectLoadError(reg, R"({"format": "openinspect.flow", "version": 2, "nodes": []})",
                    "unsupported flow version 2");
    expectLoadError(reg, flowJson(kConstA, R"("nodez": 1, )"), "unknown key \"nodez\"");
    expectLoadError(reg, flowJson(""), "non-empty");
    expectLoadError(reg, flowJson(R"({"id": "x", "op": "nope.op"})"),
                    "unknown operator \"nope.op\"", oi::StatusCode::kNotFound);
    expectLoadError(reg, flowJson(std::string(kConstA) + "," + kConstA), "duplicate node id \"a\"");
    expectLoadError(reg, flowJson(R"({"id": "1a", "op": "test.const_int"})"), "invalid node id");
    expectLoadError(reg, flowJson(R"({"id": "a.b", "op": "test.const_int"})"), "invalid node id");
    expectLoadError(reg, flowJson(R"({"id": "input", "op": "test.const_int"})"), "reserved");
    expectLoadError(reg, flowJson(R"({"id": "a", "op": "test.const_int", "param": {}})"),
                    "unknown key \"param\" in a node");
    expectLoadError(reg,
                    flowJson(ab + R"({"id": "s", "op": "test.add", "inputs": {"a": "a.value"}})"),
                    "node \"s\" input \"b\" is not connected");
    expectLoadError(
        reg,
        flowJson(
            ab +
            R"({"id": "s", "op": "test.add", "inputs": {"a": "a.value", "b": "b.value", "c": "a.value"}})"),
        "has no input port \"c\"");
    expectLoadError(
        reg,
        flowJson(ab +
                 R"({"id": "s", "op": "test.add", "inputs": {"a": "a.value", "b": "b.nope"}})"),
        "unknown source \"b.nope\"");
    expectLoadError(
        reg,
        flowJson(ab + R"({"id": "m", "op": "test.image_mean", "inputs": {"image": "a.value"}})"),
        "expects Image but \"a.value\" is std::int64_t");
    // 环：x 和 y 互相依赖，z 依赖 x。
    expectLoadError(
        reg,
        flowJson(std::string(kConstA) + "," +
                 R"({"id": "x", "op": "test.add", "inputs": {"a": "y.sum", "b": "a.value"}},
                                {"id": "y", "op": "test.add", "inputs": {"a": "x.sum", "b": "a.value"}},
                                {"id": "z", "op": "test.add", "inputs": {"a": "x.sum", "b": "a.value"}})"),
        "cycle; these nodes are on it or depend on it: \"x\", \"y\", \"z\"");
    expectLoadError(reg, flowJson(R"({"id": "s", "op": "test.faulty", "inputs": {"x": "s.y"}})"),
                    "cycle");
    expectLoadError(reg, flowJson(kConstA, R"("outputs": ["a.nope"], )"), "unknown flow output");
    expectLoadError(
        reg,
        flowJson(kConstA,
                 R"("inputs": [{"name": "x", "type": "Image"}], "outputs": ["input.x"], )"),
        "unknown flow output");
    expectLoadError(reg, flowJson(kConstA, R"("part_id_from": 1, )"), "must be a string");
    expectLoadError(reg, flowJson(kConstA, R"("part_id_from": "a.nope", )"),
                    "unknown \"part_id_from\" output \"a.nope\"");
    expectLoadError(reg, flowJson(kConstA, R"("part_id_from": "a.value", )"),
                    "\"part_id_from\" expects std::string but \"a.value\" is std::int64_t");
    expectLoadError(
        reg,
        flowJson(
            kConstA,
            R"("inputs": [{"name": "x", "type": "std::string"}], "part_id_from": "input.x", )"),
        "unknown \"part_id_from\" output");
    expectLoadError(reg,
                    flowJson(R"({"id": "f", "op": "test.faulty", "params": {"mode": "init_fail"},
                                     "inputs": {"x": "a.value"}},)" +
                             std::string(kConstA)),
                    "node \"f\" (test.faulty): init failed: template missing",
                    oi::StatusCode::kNotFound);
}

void testRunErrors() {
    const TestRegistry reg;
    auto runWithMode = [&](const std::string& mode, oi::FlowRunReport* report) {
        std::unique_ptr<oi::Flow> flow;
        const oi::Status st = oi::Flow::fromJson(
            flowJson(std::string(kConstA) +
                     R"(, {"id": "f", "op": "test.faulty", "params": {"mode": ")" + mode +
                     R"("}, "inputs": {"x": "a.value"}},
                     {"id": "after", "op": "test.faulty", "inputs": {"x": "a.value"}})"),
            reg, &flow);
        CHECK(st.ok());
        if (!flow) return st;
        oi::Context ctx;
        return flow->run(ctx, report);
    };

    FaultyOp::runs = 0;
    oi::FlowRunReport report;
    oi::Status st = runWithMode("fail", &report);
    CHECK(st.code() == oi::StatusCode::kInternal && contains(st.message(), "node \"f\"") &&
          contains(st.message(), "boom"));
    CHECK(report.nodes.size() == 2 && !report.nodes.back().status.ok());
    CHECK(FaultyOp::runs == 1);  // 出错后 after 没有执行

    st = runWithMode("throw", nullptr);
    CHECK(st.code() == oi::StatusCode::kInternal && contains(st.message(), "kaboom"));
    st = runWithMode("wrong_type", nullptr);
    CHECK(contains(st.message(), "wrote double to \"f.y\" but declared std::int64_t"));
    st = runWithMode("silent", nullptr);
    CHECK(contains(st.message(), "did not write output \"f.y\""));
    CHECK(runWithMode("ok", nullptr).ok());
}

void testValueTypeNames() {
    CHECK(std::string(oi::valueTypeName(oi::Value{})) == "std::monostate");
    CHECK(std::string(oi::valueTypeName(true)) == "bool");
    CHECK(std::string(oi::valueTypeName(std::int64_t{1})) == "std::int64_t");
    CHECK(std::string(oi::valueTypeName(1.0)) == "double");
    CHECK(std::string(oi::valueTypeName(std::string("s"))) == "std::string");
    CHECK(std::string(oi::valueTypeName(oi::Image{})) == "Image");
    CHECK(std::string(oi::valueTypeName(oi::Region{})) == "Region");
    CHECK(std::string(oi::valueTypeName(oi::Pose2D{})) == "Pose2D");
    CHECK(std::string(oi::valueTypeName(std::vector<oi::Pose2D>{})) == "std::vector<Pose2D>");
    CHECK(std::string(oi::valueTypeName(std::vector<oi::Detection>{})) == "std::vector<Detection>");
    CHECK(std::string(oi::valueTypeName(std::vector<oi::Measurement>{})) ==
          "std::vector<Measurement>");
    CHECK(std::string(oi::valueTypeName(oi::AnomalyResult{})) == "AnomalyResult");
    CHECK(std::string(oi::valueTypeName(std::vector<oi::Line2D>{})) == "std::vector<Line2D>");
    CHECK(std::string(oi::valueTypeName(std::vector<oi::Circle2D>{})) == "std::vector<Circle2D>");
}

// 流程端口类型校验：识别 std::vector<Line2D> 与 std::vector<Circle2D>，并拒绝错配类型。
void testGeometryPortTypes() {
    class LinePassOp : public oi::IOperator {
    public:
        oi::OperatorInfo info() const override {
            auto i = baseInfo("test.line_pass");
            i.inputs = {{"lines", "std::vector<Line2D>"}};
            i.outputs = {{"lines", "std::vector<Line2D>"}};
            return i;
        }
        oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
        oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                       const std::vector<std::string>& out) override {
            ctx.set(out[0], *ctx.get<std::vector<oi::Line2D>>(in[0]));
            return oi::Status::Ok();
        }
    };
    class CirclePassOp : public oi::IOperator {
    public:
        oi::OperatorInfo info() const override {
            auto i = baseInfo("test.circle_pass");
            i.inputs = {{"circles", "std::vector<Circle2D>"}};
            i.outputs = {{"circles", "std::vector<Circle2D>"}};
            return i;
        }
        oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
        oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                       const std::vector<std::string>& out) override {
            ctx.set(out[0], *ctx.get<std::vector<oi::Circle2D>>(in[0]));
            return oi::Status::Ok();
        }
    };

    oi::Registry reg;
    CHECK(reg.add([]() -> std::unique_ptr<oi::IOperator> { return std::make_unique<LinePassOp>(); })
              .ok());
    CHECK(
        reg.add([]() -> std::unique_ptr<oi::IOperator> { return std::make_unique<CirclePassOp>(); })
            .ok());

    const std::string ok_json = R"({
      "format": "openinspect.flow", "version": 1,
      "inputs": [
        {"name": "lines", "type": "std::vector<Line2D>"},
        {"name": "circles", "type": "std::vector<Circle2D>"}
      ],
      "nodes": [
        {"id": "l", "op": "test.line_pass", "inputs": {"lines": "input.lines"}},
        {"id": "c", "op": "test.circle_pass", "inputs": {"circles": "input.circles"}}
      ],
      "outputs": ["l.lines", "c.circles"]
    })";
    std::unique_ptr<oi::Flow> flow;
    const oi::Status st = oi::Flow::fromJson(ok_json, reg, &flow);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok() && flow != nullptr);
    if (flow) {
        oi::Line2D ln;
        ln.p1_px = {1.0, 2.0};
        ln.p2_px = {3.0, 4.0};
        oi::Circle2D cr;
        cr.center_px = {5.0, 6.0};
        cr.radius_px = 7.0;
        oi::Context ctx;
        ctx.set("input.lines", std::vector<oi::Line2D>{ln});
        ctx.set("input.circles", std::vector<oi::Circle2D>{cr});
        CHECK(flow->run(ctx).ok());
        const auto* out_l = ctx.get<std::vector<oi::Line2D>>("l.lines");
        const auto* out_c = ctx.get<std::vector<oi::Circle2D>>("c.circles");
        CHECK(out_l != nullptr && out_l->size() == 1 && out_l->front().p2_px.y == 4.0);
        CHECK(out_c != nullptr && out_c->size() == 1 && out_c->front().radius_px == 7.0);

        // 运行时塞入错的类型（用 Circle2D 冒充 Line2D）应被流程校验拦下。
        oi::Context bad_ctx;
        bad_ctx.set("input.lines", std::vector<oi::Circle2D>{cr});
        bad_ctx.set("input.circles", std::vector<oi::Circle2D>{cr});
        const oi::Status bad_run = flow->run(bad_ctx);
        CHECK(!bad_run.ok() && contains(bad_run.message(), "std::vector<Circle2D>") &&
              contains(bad_run.message(), "std::vector<Line2D>"));
    }

    // 加载期把 std::vector<Line2D> 接到 std::vector<Circle2D> 端口应报错。
    const std::string bad_wire = R"({
      "format": "openinspect.flow", "version": 1,
      "inputs": [{"name": "lines", "type": "std::vector<Line2D>"}],
      "nodes": [
        {"id": "c", "op": "test.circle_pass", "inputs": {"circles": "input.lines"}}
      ],
      "outputs": ["c.circles"]
    })";
    expectLoadError(reg, bad_wire, "std::vector<Line2D>");
}

// 算子通过 setHost() 拿到注册表，在 init() 里创建推理后端。
void testInferenceBackendInFlow() {
    TestRegistry reg;
    const std::string inputs = R"("inputs": [{"name": "x", "type": "double"}], )";
    const std::string node = R"({"id": "n", "op": "test.infer", "inputs": {"x": "input.x"})";

    // 没有注册后端："auto" 在加载流程时就报错。
    expectLoadError(reg, flowJson(node + "}", inputs), "no inference backend is registered",
                    oi::StatusCode::kUnavailable);

    CHECK(reg.addBackend(&makeDoubleBackend).ok());
    std::unique_ptr<oi::Flow> flow;
    oi::Status st = oi::Flow::fromJson(flowJson(node + "}", inputs), reg, &flow);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok());
    if (flow) {
        oi::Context ctx;
        ctx.set("input.x", 1.25);
        CHECK(flow->run(ctx).ok());
        CHECK(ctx.get<double>("n.y") != nullptr && *ctx.get<double>("n.y") == 2.5);
        ctx.set("input.x", -3.0);
        CHECK(flow->run(ctx).ok());
        CHECK(ctx.get<double>("n.y") != nullptr && *ctx.get<double>("n.y") == -6.0);
    }

    // 按名字指定后端。
    CHECK(oi::Flow::fromJson(flowJson(node + R"(, "params": {"backend": "infer.double"}})", inputs),
                             reg, &flow)
              .ok());
    expectLoadError(reg, flowJson(node + R"(, "params": {"backend": "infer.nope"}})", inputs),
                    "node \"n\" (test.infer): init failed: unknown inference backend 'infer.nope'",
                    oi::StatusCode::kNotFound);

    // 不经过宿主直接 init()：算子拿不到注册表。
    auto op = reg.create("test.infer");
    CHECK(op != nullptr);
    if (op) CHECK(op->init({}).code() == oi::StatusCode::kFailedPrecondition);
}

std::string modelNode(const std::string& id, const std::string& params) {
    return R"({"id": ")" + id + R"(", "op": "test.model", "params": {)" + params + "}}";
}

// 跑一次，返回某个节点的 above 和 total（写成 "true 3"）。
std::string runModel(oi::Flow& flow, const std::string& id) {
    oi::Context ctx;
    const oi::Status st = flow.run(ctx);
    if (!st.ok()) return st.message();
    const auto* above = ctx.get<bool>(id + ".above");
    const auto* total = ctx.get<std::int64_t>(id + ".total");
    if (above == nullptr || total == nullptr) return "missing output";
    return (*above ? "true " : "false ") + std::to_string(*total);
}

// 只改参数（fromJson 的 previous）：没变的节点共用实例，变了的新建，模型没换就不重新加载。
void testReusePrevious() {
    const TestRegistry reg;
    const std::string first =
        flowJson(modelNode("m", R"("threshold": 0.5)") + "," + modelNode("other", ""));
    std::unique_ptr<oi::Flow> flow;
    CHECK(oi::Flow::fromJson(first, reg, &flow).ok());
    if (!flow) return;
    CHECK(runModel(*flow, "m") == "true 1");
    CHECK(runModel(*flow, "other") == "true 2");

    // m 的阈值变了：新实例，模型共用；other 没变：还是原来的实例，累计接着加。
    ModelOp::model_loads = 0;
    ModelOp::inits = 0;
    const std::string raised =
        flowJson(modelNode("m", R"("threshold": 0.7)") + "," + modelNode("other", ""));
    std::unique_ptr<oi::Flow> next;
    CHECK(oi::Flow::fromJson(raised, reg, &next, "", flow.get()).ok());
    CHECK(ModelOp::inits == 1 && ModelOp::model_loads == 0);
    // 换上以前，原来的照样能跑。
    CHECK(runModel(*flow, "m") == "true 3");
    flow = std::move(next);  // 换上新的，放掉原来的
    if (!flow) return;
    CHECK(runModel(*flow, "m") == "false 1");
    CHECK(runModel(*flow, "other") == "true 5");

    // 加载失败：原来的不受影响。
    std::unique_ptr<oi::Flow> bad;
    const std::string zero =
        flowJson(modelNode("m", R"("threshold": 0)") + "," + modelNode("other", ""));
    const oi::Status st = oi::Flow::fromJson(zero, reg, &bad, "", flow.get());
    CHECK(st.code() == oi::StatusCode::kInvalidArgument && bad == nullptr);
    CHECK(contains(st.message(), "node \"m\" (test.model): init failed: threshold must not be 0"));
    CHECK(runModel(*flow, "m") == "false 3");

    // 换了模型：重新加载。
    ModelOp::model_loads = 0;
    const std::string other_model =
        flowJson(modelNode("m", R"("model_path": "b.onnx")") + "," + modelNode("other", ""));
    CHECK(oi::Flow::fromJson(other_model, reg, &next, "", flow.get()).ok());
    CHECK(ModelOp::model_loads == 1);

    // 同一个 ID 换了算子、不给 previous：都从头加载。
    CHECK(oi::Flow::fromJson(flowJson(R"({"id": "m", "op": "test.const_int"})"), reg, &next, "",
                             flow.get())
              .ok());
    ModelOp::model_loads = 0;
    CHECK(oi::Flow::fromJson(raised, reg, &next, "", next.get()).ok());
    CHECK(ModelOp::model_loads == 2);
    CHECK(oi::Flow::fromJson(raised, reg, &next).ok());
    CHECK(ModelOp::model_loads == 4);
}

// 相减。swapped：换过以后的，端口的顺序反过来，多一个参数。
template <bool swapped>
class MinusOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        auto i = baseInfo("test.minus");
        i.inputs = {{"a", "std::int64_t"}, {"b", "std::int64_t"}};
        i.outputs = {{"difference", "std::int64_t"}};
        if (swapped) {
            std::swap(i.inputs[0], i.inputs[1]);
            i.params = {{"extra", "", std::int64_t{1000}, 0, 0}};
        }
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        const std::int64_t first = *ctx.get<std::int64_t>(in[0]);
        const std::int64_t second = *ctx.get<std::int64_t>(in[1]);
        ctx.set(out[0], swapped ? 1000 + second - first : first - second);
        return oi::Status::Ok();
    }
};

// 流程加载以后算子换过（Registry::replace）：没变的节点还用原来的实例，端口也按原来的顺序。
void testReuseReplacedOperator() {
    TestRegistry reg;
    CHECK(reg.add(&make<MinusOp<false>>).ok());
    const auto json = [](int a, const std::string& params) {
        return flowJson(R"({"id": "a", "op": "test.const_int", "params": {"value": )" +
                        std::to_string(a) + "}}, " + kConstB +
                        R"(, {"id": "m", "op": "test.minus", "params": {)" + params +
                        R"(}, "inputs": {"a": "a.value", "b": "b.value"}})");
    };
    const auto difference = [](oi::Flow& flow) {
        oi::Context ctx;
        CHECK(flow.run(ctx).ok());
        const auto* value = ctx.get<std::int64_t>("m.difference");
        return value == nullptr ? -1 : *value;
    };
    std::unique_ptr<oi::Flow> flow;
    std::unique_ptr<oi::Flow> next;
    CHECK(oi::Flow::fromJson(json(10, ""), reg, &flow).ok());
    if (!flow) return;
    CHECK(difference(*flow) == 7);

    CHECK(reg.replace(&make<MinusOp<true>>).ok());
    CHECK(oi::Flow::fromJson(json(20, ""), reg, &next, "", flow.get()).ok());
    CHECK(next != nullptr && difference(*next) == 17);
    // 再接着改一次，还是原来的。
    CHECK(oi::Flow::fromJson(json(30, ""), reg, &next, "", next.get()).ok());
    CHECK(next != nullptr && difference(*next) == 27);

    // 它自己的参数变了，或者从头加载：用新的。
    CHECK(oi::Flow::fromJson(json(20, R"("extra": 5)"), reg, &next, "", flow.get()).ok());
    CHECK(next != nullptr && difference(*next) == 1017);
    CHECK(oi::Flow::fromJson(json(20, ""), reg, &next).ok());
    CHECK(next != nullptr && difference(*next) == 1017);

    // 算子已经从注册表里去掉：没变的节点照用。
    CHECK(reg.remove("test.minus"));
    CHECK(oi::Flow::fromJson(json(20, ""), reg, &next, "", flow.get()).ok());
    CHECK(next != nullptr && difference(*next) == 17);
}

// 一边跑一边反复换：加载在这个线程里做，另一个线程在跑原来的。
void testReuseWhileRunning() {
    const TestRegistry reg;
    const auto json = [](int i) {
        return flowJson(modelNode("m", R"("threshold": 0.)" + std::to_string(1 + i % 9)) + "," +
                        modelNode("other", ""));
    };
    std::unique_ptr<oi::Flow> flow;
    CHECK(oi::Flow::fromJson(json(0), reg, &flow).ok());
    if (!flow) return;
    ModelOp::model_loads = 0;
    std::int64_t runs = 0;
    for (int i = 1; i <= 50; ++i) {
        std::unique_ptr<oi::Flow> next;
        std::atomic<bool> loaded{false};
        std::thread worker([&] {
            do {
                CHECK(runModel(*flow, "other") == "true " + std::to_string(++runs));
            } while (!loaded);
        });
        const oi::Status st = oi::Flow::fromJson(json(i), reg, &next, "", flow.get());
        loaded = true;
        worker.join();
        CHECK(st.ok() && next != nullptr);
        if (next) flow = std::move(next);
    }
    CHECK(ModelOp::model_loads == 0);
}

// 用真正的插件跑一遍：example.threshold_count。
void testWithExamplePlugin() {
#ifdef OI_TEST_PLUGIN_DIR
    oi::Registry reg;
    oi::PluginLoader loader;
    CHECK(loader.loadDirectory(OI_TEST_PLUGIN_DIR, reg).empty());
    const std::string json = R"({
      "format": "openinspect.flow", "version": 1,
      "inputs": [{"name": "image", "type": "Image"}],
      "nodes": [{"id": "count", "op": "example.threshold_count",
                 "params": {"threshold": 100, "max_count": 10},
                 "inputs": {"image": "input.image"}}],
      "outputs": ["count.measurements"]
    })";
    std::unique_ptr<oi::Flow> flow;
    oi::Status st = oi::Flow::fromJson(json, reg, &flow);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok());
    if (!flow) return;
    oi::Image img = oi::Image::allocate(8, 4, 1, oi::PixelDepth::kU8);
    for (int i = 0; i < 6; ++i) img.data[i] = 200;  // 6 个亮像素
    oi::Context ctx;
    ctx.set("input.image", img);
    CHECK(flow->run(ctx).ok());
    const auto* ms = ctx.get<std::vector<oi::Measurement>>("count.measurements");
    CHECK(ms != nullptr && ms->size() == 1 && ms->front().value == 6.0 &&
          ms->front().verdict == oi::Verdict::kPass);

    std::string bad = json;
    bad.replace(bad.find("100"), 3, "300");
    expectLoadError(reg, bad, "must be between 0 and 255");
#endif
}

}  // namespace

int main() {
    testTopologicalOrderAndRun();
    testFlowInputsAndParams();
    testChoiceParams();
    testPathParams();
    testLoadErrors();
    testRunErrors();
    testValueTypeNames();
    testGeometryPortTypes();
    testInferenceBackendInFlow();
    testReusePrevious();
    testReuseReplacedOperator();
    testReuseWhileRunning();
    testWithExamplePlugin();
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
