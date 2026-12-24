// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 显卡加速的测试共用的部分（test_acceleration.cpp、test_acceleration_check.cpp）：假的显卡、推理后端、
// 算子和运行库文件，起服务调接口的小工具。不需要显卡，也不碰 NVIDIA 的东西。
#pragma once

#include <httplib.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "acceleration.h"
#include "oi/inference.h"
#include "oi/select_backend.h"
#include "run_test_support.h"
#include "sha256.h"
#include "station_server.h"

namespace station_test {

using oi::Status;
using oi::StatusCode;
using oi::station::GpuInfo;

inline const std::string kUrl = "/api/v1/acceleration";
inline const std::string kJson = "application/json";

inline std::vector<GpuInfo> g_gpus;        // 这台电脑上的显卡
inline oi::tensorrt::Settings g_settings;  // 服务告诉插件的
inline const GpuInfo kRtx4060 = {"NVIDIA GeForce RTX 4060", "591.44", "", 8.9};

// 假的显卡出什么毛病，和真的毛病一样由推理后端报出来。
struct Faults {
    std::string load;            // 加载失败时的消息
    std::string infer;           // 推理失败时的消息
    float compute = 0;           // 小模型的结果差多少
    float box = 0;               // 目标的框差多少像素
    float score = 0;             // 分数差多少
    int infer_after = 0;         // 推理这么多次以后才出毛病
    std::atomic<int> infers{0};  // 显卡上推理了几次（不算小模型）
};
inline Faults g_faults;

// 小模型（acceleration_check.cpp 的 kTinyModel）真的算；别的模型输出固定的几个目标：
// 中心、宽高、分数、类别。加载显卡上的模型时在 cache_dir 里存一个文件。
class FakeBackend : public oi::IInferenceBackend {
public:
    explicit FakeBackend(bool gpu) : gpu_(gpu) {}
    oi::BackendInfo info() const override {
        return {gpu_ ? "infer.tensorrt" : "infer.cpu", "1.0.0", "Apache-2.0", "for tests",
                gpu_ ? 300 : 200};
    }
    bool available() const override { return !gpu_ || g_settings.enabled; }
    Status load(const oi::ModelSpec& spec) override {
        const fs::path path = fs::u8path(spec.onnx_path);
        tiny_ = path.filename() == "tiny.onnx";
        if (!gpu_ || tiny_) return Status::Ok();
        if (!g_faults.load.empty()) return Status(StatusCode::kInvalidArgument, g_faults.load);
        const fs::path cache = fs::u8path(g_settings.cache_dir);
        fs::create_directories(cache);
        writeFile(cache / "model.engine", "compiled");
        return Status::Ok();
    }
    std::vector<oi::TensorDesc> inputs() const override { return {}; }
    std::vector<oi::TensorDesc> outputs() const override { return {}; }
    Status infer(const std::vector<oi::Tensor>& in, std::vector<oi::Tensor>* out) override {
        out->resize(1);
        std::vector<float>& data = (*out)[0].data;
        data.clear();
        if (tiny_) {
            for (std::size_t at = 0; at < 36; ++at) {
                float sum = g_faults.compute;
                for (std::size_t k = 0; k < 9; ++k) {
                    sum += static_cast<float>(k + 1) *
                           in[0].data[(at / 6 + k / 3) * 8 + at % 6 + k % 3];
                }
                data.push_back(sum);
            }
            return Status::Ok();
        }
        const bool faulty = gpu_ && ++g_faults.infers > g_faults.infer_after;
        if (faulty && !g_faults.infer.empty()) return Status(StatusCode::kInternal, g_faults.infer);
        const float box = faulty ? g_faults.box : 0, score = faulty ? g_faults.score : 0;
        data = {100 + box, 100, 40, 30, 0.9f + score, 0,  //
                300,       200, 50, 50, 0.6f,         1};
        return Status::Ok();
    }

private:
    const bool gpu_;
    bool tiny_ = false;
};

// 像真的检测、缺陷检测算子那样加载模型，输出检测结果或热力图。
template <bool kAnomaly>
class FakeModelOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo info;
        info.name = kAnomaly ? "anomaly.dinomaly" : "detect.rf_detr";
        info.version = "1.0.0";
        info.license = "Apache-2.0";
        info.inputs = {{"image", "Image", ""}};
        info.outputs = {kAnomaly ? oi::PortDef{"result", "AnomalyResult", ""}
                                 : oi::PortDef{"detections", "std::vector<Detection>", ""}};
        info.params = {{"model_path", "", std::string()},
                       {"backend", "", std::string("auto")},
                       {"device", "", std::string("auto")}};
        if (!kAnomaly) info.params.push_back({"score_threshold", "", 0.5, 0.0, 1.0});
        return info;
    }
    void setHost(const oi::HostServices& host) override { registry_ = host.registry; }
    Status init(const oi::Params& params) override {
        const auto text = [&params](const char* name, const char* otherwise) -> std::string {
            const auto it = params.find(name);
            return it == params.end() ? otherwise : std::get<std::string>(it->second);
        };
        const std::string device = text("device", "auto");
        const Status st = oi::selectBackend(*registry_, text("backend", "auto"), device, &backend_);
        if (!st.ok()) return st;
        oi::ModelSpec spec;
        spec.onnx_path = text("model_path", "");
        spec.device = device;
        return backend_->load(spec);
    }
    Status run(oi::Context& ctx, const std::vector<std::string>&,
               const std::vector<std::string>& out) override {
        std::vector<oi::Tensor> outputs;
        const Status st = backend_->infer({}, &outputs);
        if (!st.ok()) return st;
        const std::vector<float>& data = outputs[0].data;
        if (kAnomaly) {
            oi::AnomalyResult result;
            result.score = data[4];
            result.heatmap = oi::Image::allocate(4, 4, 1, oi::PixelDepth::kF32);
            std::memset(result.heatmap.data.get(), 0, result.heatmap.stride * 4);
            ctx.set(out[0], oi::Value(result));
            return st;
        }
        std::vector<oi::Detection> detections;
        for (std::size_t i = 0; i < data.size(); i += 6) {
            oi::Detection d;
            d.box.cx = data[i], d.box.cy = data[i + 1];
            d.box.width = data[i + 2], d.box.height = data[i + 3];
            d.confidence = data[i + 4];
            d.class_id = static_cast<int>(data[i + 5]);
            detections.push_back(d);
        }
        ctx.set(out[0], oi::Value(detections));
        return st;
    }

private:
    const oi::Registry* registry_ = nullptr;
    std::unique_ptr<oi::IInferenceBackend> backend_;
};

inline oi::Registry& modelRegistry() {
    static oi::Registry registry;
    static const bool ready = [] {
        CHECK(registry.addCameraDriver(&makeRunDriver).ok());
        CHECK(registry
                  .add([]() -> std::unique_ptr<oi::IOperator> {
                      return std::make_unique<FakeModelOp<false>>();
                  })
                  .ok());
        CHECK(registry
                  .add([]() -> std::unique_ptr<oi::IOperator> {
                      return std::make_unique<FakeModelOp<true>>();
                  })
                  .ok());
        CHECK(registry
                  .addBackend([]() -> std::unique_ptr<oi::IInferenceBackend> {
                      return std::make_unique<FakeBackend>(true);
                  })
                  .ok());
        CHECK(registry
                  .addBackend([]() -> std::unique_ptr<oi::IInferenceBackend> {
                      return std::make_unique<FakeBackend>(false);
                  })
                  .ok());
        return true;
    }();
    (void)ready;
    return registry;
}

inline std::uint32_t crc32(const std::string& data) {
    std::uint32_t crc = 0xffffffffu;
    for (const char c : data) {
        crc ^= static_cast<unsigned char>(c);
        for (int k = 0; k < 8; ++k) crc = (crc & 1) != 0 ? 0xedb88320u ^ (crc >> 1) : crc >> 1;
    }
    return ~crc;
}

// 不压缩的 ZIP。
inline std::string makeZip(const std::vector<std::pair<std::string, std::string>>& files) {
    const auto put = [](std::string* out, std::uint32_t value, int bytes) {
        for (int i = 0; i < bytes; ++i) *out += static_cast<char>(value >> (8 * i) & 0xff);
    };
    std::string zip, directory;
    for (const auto& file : files) {
        const auto size = static_cast<std::uint32_t>(file.second.size());
        const auto name_size = static_cast<std::uint32_t>(file.first.size());
        const auto offset = static_cast<std::uint32_t>(zip.size());
        std::string common;  // 两处一样的部分：版本、标志、方法、时间、校验值、大小、名字的长度
        put(&common, 20, 2), put(&common, 0, 8), put(&common, crc32(file.second), 4);
        put(&common, size, 4), put(&common, size, 4), put(&common, name_size, 4);
        zip += "PK\3\4" + common + file.first + file.second;
        directory += std::string("PK\1\2\x14\0", 6) + common;
        put(&directory, 0, 10), put(&directory, offset, 4);
        directory += file.first;
    }
    const auto count = static_cast<std::uint32_t>(files.size());
    const auto at = static_cast<std::uint32_t>(zip.size());
    zip += directory + std::string("PK\5\6\0\0\0\0", 8);
    put(&zip, count, 2), put(&zip, count, 2);
    put(&zip, static_cast<std::uint32_t>(directory.size()), 4), put(&zip, at, 4), put(&zip, 0, 2);
    return zip;
}

inline const std::string kWheel = makeZip({{"libs/a.dll", std::string(5000, 'a')},
                                           {"libs/__init__.py", "import os"},
                                           {"libs/b.dll", "bbb"},
                                           {"x.dist-info/LICENSE.txt", "NVIDIA"}});

inline oi::station::RuntimePackage testPackage(const std::string& wheel = kWheel) {
    oi::station::RuntimePackage p;
    p.version = "1.8.2.18";
    p.file = "runtime.whl";
    p.size_bytes = wheel.size();
    p.libraries = {"a.dll", "b.dll"};
    p.path = "51/af/runtime.whl";
    oi::station::Sha256 hash;
    hash.update(wheel.data(), wheel.size());
    p.sha256 = hash.finish();
    return p;
}

struct Fixture {
    TempDir dir;
    fs::path data_dir = dir.path / "data";
    oi::station::StationServerOptions options;
    std::unique_ptr<oi::station::StationServer> server;
    std::unique_ptr<httplib::Client> cli;
    httplib::Headers admin, eng;

    Fixture() {
        g_gpus = {kRtx4060};
        g_settings = {};
        g_faults.load.clear();
        g_faults.infer.clear();
        g_faults.compute = g_faults.box = g_faults.score = 0;
        g_faults.infer_after = g_faults.infers = 0;
        const auto node = [](const char* id, const Json& params) {
            return Json{{"id", id},
                        {"op", "detect.rf_detr"},
                        {"params", params},
                        {"inputs", {{"image", "input.image"}}}};
        };
        const Json flow = {{"format", "openinspect.flow"},
                           {"version", 1},
                           {"name", "x"},
                           {"inputs", Json::array({{{"name", "image"}, {"type", "Image"}}})},
                           {"nodes", Json::array({node("detect", Json::object()),
                                                  node("on_cpu", {{"device", "cpu"}})})}};
        writeFile(dir.path / "flow.json", flow.dump());
        Json top = station("top", "cam_a");
        top["flow"] = "flow.json";
        writeStationFile(dir.path / "station.json", {top});
        writeUsersFile(dir.path / "users.json");
        fs::create_directories(data_dir);
        options.station_file = (dir.path / "station.json").u8string();
        options.users_file = (dir.path / "users.json").u8string();
        options.data_dir = data_dir.u8string();
        options.runtime_package = testPackage();
        options.find_gpus = [](const std::string&) { return g_gpus; };
        options.acceleration.configure = [](const oi::tensorrt::Settings& s) { g_settings = s; };
    }
    void start() {
        cli.reset();
        server.reset();
        server = std::make_unique<oi::station::StationServer>(modelRegistry(), options);
        CHECK(server->start("127.0.0.1", 0).ok());
        cli = std::make_unique<httplib::Client>("127.0.0.1", server->port());
        admin = bearer(loginToken(*cli, "li"));
        eng = bearer(loginToken(*cli, "zhang"));
    }
    Json get() { return parseBody(cli->Get(kUrl)); }
    std::string upload(const std::string& bytes) {
        const Json j =
            parseBody(cli->Post("/api/v1/uploads", admin, bytes, "application/octet-stream"));
        CHECK(j.contains("upload"));
        return j["upload"]["id"].get<std::string>();
    }
    httplib::Result install(const std::string& id, bool accept = true) {
        const Json body = {{"upload", id}, {"accept_license", accept}};
        return cli->Post(kUrl + "/runtime", admin, body.dump(), kJson);
    }
    httplib::Result enable(bool on) {
        return cli->Put(kUrl, admin, Json{{"enabled", on}}.dump(), kJson);
    }
    Json settings() const { return Json::parse(fileText(data_dir / "acceleration.json")); }
    // 当作显卡检查已经通过，重启服务。
    void passCheck() {
        Json j = settings();
        j["passed"] = {
            {"gpu", kRtx4060.name}, {"driver", kRtx4060.driver}, {"runtime", "1.8.2.18"}};
        writeFile(data_dir / "acceleration.json", j.dump());
        start();
    }
    // 开始运行，返回第一个工位用的推理后端，再停下。
    Json backendsOfRun() {
        CHECK(cli->Post("/api/v1/run/start", eng)->status == 200);
        const Json run = parseBody(cli->Get("/api/v1/run"));
        CHECK(cli->Post("/api/v1/run/stop", eng)->status == 200);
        CHECK(parseBody(cli->Get("/api/v1/run"))["stations"][0]["backends"] == Json::array());
        return run["stations"][0]["backends"];
    }
    std::vector<std::string> audit(const std::string& action) const {
        std::vector<std::string> targets;
        for (const Json& e : readAuditFile(data_dir / "audit.jsonl")) {
            if (e["action"] == action) {
                targets.push_back(e["target"].get<std::string>() + " " +
                                  e["result"].get<std::string>());
            }
        }
        return targets;
    }
};

}  // namespace station_test
