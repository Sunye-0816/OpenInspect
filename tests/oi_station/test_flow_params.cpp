// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行中改参数接口测试（docs/api/service-api.md 3.30，PUT /api/v1/stations/{id}/flow/params）：
// 1. 鉴权（401、403）、404、全部检查顺序（stopping > 锁 > If-Match > 400 changes > 无改动 200
//    > needs_stop / side_effects > flow_file_changed > 加载错误含 node/param 推断）、
//    null 删键、未知字段与节点顺序保留、审计日志 UTF-8 截断；
// 2. 运行中改阈值：两个共用流程的工位同时切换，from_seq 前后判定严格一致，seq 连续，第三个
//    工位不受影响，flow_revision / 备份 / 审计 / config_changed 均正确；改回去还原文件内容；
// 3. 加载失败与写盘（备份）失败回滚：文件和运行中工位均不变；
// 4. 运行中外部改流程文件报 409 flow_file_changed，停机重启后恢复；停机时改参数（含
//    needs_stop）正常写入，applied 为空，下次启动生效；
// 5. 并发压测：一边连续启停、一边反复改参数几十轮，无死锁、TSan 无报告、最终文件与最后一次
//    200 返回一致。

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "api_json.h"
#include "config_files.h"
#include "oi/camera.h"
#include "oi/operator.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"
#include "run_test_support.h"
#include "station_server.h"
#include "time_text.h"

namespace {

using namespace station_test;

// ---------- 辅助算子与可控慢停相机 ----------

struct SlowStopGate {
    std::mutex mutex;
    std::condition_variable cv;
    bool hold = false;
    bool stopping = false;

    void reset() {
        std::lock_guard<std::mutex> lock(mutex);
        hold = false;
        stopping = false;
    }
    void arm() {
        std::lock_guard<std::mutex> lock(mutex);
        hold = true;
        stopping = false;
    }
    void release() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            hold = false;
        }
        cv.notify_all();
    }
    bool waitEntered(int timeout_ms = 5000) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return stopping; });
    }
};

SlowStopGate g_stop_gate;

// 带可改参数、needs_stop 参数、字符串参数以及可触发 init() 错误的测试算子。
class ParamTestOp final : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "test.live_params";
        i.label = "改参数测试算子";
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary = "Operator for testing PUT /flow/params";
        i.inputs = {{"image", "Image", "图像"}};
        i.outputs = {{"measurements", "std::vector<Measurement>", "测量"}};

        oi::ParamDef stop_p{"model_path", "Needs stop", std::string("a.onnx"), 0, 0, "模型"};
        stop_p.needs_stop = true;

        i.params = {
            {"limit", "Upper limit", 10.0, 0.0, 100.0, "上限"},
            {"offset", "Offset", std::int64_t{0}, -50.0, 50.0, "偏移"},
            {"note", "Text note", std::string(""), 0, 0, "备注"},
            stop_p,
        };
        return i;
    }

    oi::Status init(const oi::Params& params) override {
        limit_ = 10.0;
        offset_ = 0;
        if (auto it = params.find("limit"); it != params.end()) {
            limit_ = std::get<double>(it->second);
        }
        if (auto it = params.find("offset"); it != params.end()) {
            offset_ = std::get<std::int64_t>(it->second);
        }
        // 特殊组合：limit == 99.0 时 init() 报不带参数名的错，测单参数/多参数 param 推断。
        if (limit_ == 99.0) {
            return {oi::StatusCode::kInvalidArgument, "forbidden combination in init"};
        }
        return oi::Status::Ok();
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        if (ctx.get<oi::Image>(in[0]) == nullptr) {
            return {oi::StatusCode::kInvalidArgument, "missing image"};
        }
        oi::Measurement m;
        m.name = "val";
        m.value = 5.0 + static_cast<double>(offset_);
        m.lower = 0.0;
        m.upper = limit_;
        m.verdict = (m.value <= limit_) ? oi::Verdict::kPass : oi::Verdict::kFail;
        ctx.set(out[0], std::vector<oi::Measurement>{m});
        return oi::Status::Ok();
    }

private:
    double limit_ = 10.0;
    std::int64_t offset_ = 0;
};

// 带副作用（side_effects = true）的算子：即使参数没标 needs_stop，运行中也不可改。
class SideEffectOp final : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "test.side_effect";
        i.label = "副作用测试算子";
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary = "Side effect operator";
        i.side_effects = true;
        i.inputs = {{"image", "Image", "图像"}};
        i.outputs = {{"ok", "bool", "完成"}};
        i.params = {{"addr", "PLC register", std::int64_t{100}, 0.0, 65535.0, "地址"}};
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context& ctx, const std::vector<std::string>&,
                   const std::vector<std::string>& out) override {
        ctx.set(out[0], true);
        return oi::Status::Ok();
    }
};

// 支持在 stop() 时卡住的假相机，用于稳定测到 RunState::kStopping。
class HoldStopCamera final : public oi::ICamera {
public:
    explicit HoldStopCamera(std::string id) : id_(std::move(id)) {}
    oi::CameraDeviceInfo device() const override {
        oi::CameraDeviceInfo info;
        info.id = id_;
        info.transport = "sim";
        return info;
    }
    oi::Status setFeature(const std::string&, const std::string&) override {
        return oi::Status::Ok();
    }
    oi::Status getFeature(const std::string&, std::string*) override {
        return {oi::StatusCode::kNotFound, "no"};
    }
    oi::Status executeCommand(const std::string&) override {
        return {oi::StatusCode::kNotFound, "no"};
    }
    oi::Status start() override { return oi::Status::Ok(); }
    oi::Status stop() override {
        std::unique_lock<std::mutex> lock(g_stop_gate.mutex);
        if (g_stop_gate.hold) {
            g_stop_gate.stopping = true;
            g_stop_gate.cv.notify_all();
            g_stop_gate.cv.wait(lock, [&] { return !g_stop_gate.hold; });
        }
        return oi::Status::Ok();
    }
    oi::Status grab(int, oi::Frame* out) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        out->frame_id = next_id_++;
        out->image = makeFrame();
        out->image.camera_id = id_;
        return oi::Status::Ok();
    }

private:
    std::string id_;
    std::uint64_t next_id_ = 1;
};

class HoldStopDriver final : public oi::ICameraDriver {
public:
    oi::CameraDriverInfo info() const override {
        oi::CameraDriverInfo i;
        i.name = "acquire.hold_stop";
        i.version = "1.0.0";
        i.license = "Apache-2.0";
        i.summary = "camera that can pause during stop()";
        return i;
    }
    bool available() const override { return true; }
    oi::Status enumerate(std::vector<oi::CameraDeviceInfo>* out) override {
        out->clear();
        return oi::Status::Ok();
    }
    oi::Status open(const oi::CameraOpenSpec& spec, std::unique_ptr<oi::ICamera>* out) override {
        *out = std::make_unique<HoldStopCamera>(spec.id);
        return oi::Status::Ok();
    }
};

oi::Registry& paramsRegistry() {
    static oi::Registry registry;
    static const bool init_done = [] {
        oi::PluginLoader loader;
        CHECK(loader.load(OI_TEST_PLUGIN_PATH, registry).ok());
        CHECK(registry.addCameraDriver(&makeRunDriver).ok());
        CHECK(registry
                  .addCameraDriver([]() -> std::unique_ptr<oi::ICameraDriver> {
                      return std::make_unique<HoldStopDriver>();
                  })
                  .ok());
        CHECK(registry
                  .add([]() -> std::unique_ptr<oi::IOperator> {
                      return std::make_unique<ParamTestOp>();
                  })
                  .ok());
        CHECK(registry
                  .add([]() -> std::unique_ptr<oi::IOperator> {
                      return std::make_unique<SideEffectOp>();
                  })
                  .ok());
        return true;
    }();
    (void)init_done;
    return registry;
}

httplib::Headers withRev(const std::string& token, const std::string& rev) {
    httplib::Headers h = bearer(token);
    h.emplace("If-Match", "\"" + rev + "\"");
    return h;
}

int statusOf(const httplib::Result& res) { return res ? res->status : -1; }

std::string flowRev(httplib::Client& cli, const std::string& station_id) {
    const Json j = parseBody(cli.Get("/api/v1/stations/" + station_id + "/flow"));
    return j.is_object() && j["revision"].is_string() ? j["revision"].get<std::string>() : "";
}

Json lastAudit(const fs::path& data_dir, const std::string& action) {
    Json last;
    for (const Json& e : readAuditFile(data_dir / "audit.jsonl")) {
        if (e.is_object() && e["action"] == action) last = e;
    }
    return last;
}

std::size_t countAudit(const fs::path& data_dir, const std::string& action) {
    std::size_t n = 0;
    for (const Json& e : readAuditFile(data_dir / "audit.jsonl")) {
        if (e.is_object() && e["action"] == action) ++n;
    }
    return n;
}

bool isValidUtf8(const std::string& s) {
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::size_t len = 0;
        if ((c & 0x80) == 0) {
            len = 1;
        } else if ((c & 0xE0) == 0xC0) {
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
        } else {
            return false;
        }
        if (i + len > s.size()) return false;
        for (std::size_t k = 1; k < len; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        }
        i += len;
    }
    return true;
}

Json makeStationCfg(const std::string& id, const std::string& driver, const std::string& cam_id,
                    const std::string& flow_rel) {
    Json cam;
    cam["driver"] = driver;
    cam["id"] = cam_id;
    Json s;
    s["id"] = id;
    s["flow"] = flow_rel;
    s["cameras"] = Json::array({cam});
    s["grab_timeout_ms"] = 100;
    s["reconnect_interval_ms"] = 100;
    return s;
}

Json makeParamFlowJson() {
    // 保留不认识的字段（ui 等）和节点先后，检验写盘后不变。
    return Json::parse(R"({
      "format": "openinspect.flow",
      "version": 1,
      "name": "参数测试流程",
      "ui": {"zoom": 1.25},
      "inputs": [{"name": "image", "type": "Image"}],
      "nodes": [
        {
          "id": "p",
          "op": "test.live_params",
          "params": {"limit": 12, "model_path": "a.onnx"},
          "inputs": {"image": "input.image"},
          "ui": {"x": 100, "y": 200}
        },
        {
          "id": "plc",
          "op": "test.side_effect",
          "params": {"addr": 100},
          "inputs": {"image": "input.image"}
        }
      ],
      "outputs": ["p.measurements", "plc.ok"]
    })");
}

// ---------------------------------------------------------------------------
// 测试 1：鉴权、404、全部 3.30 检查顺序、无改动 200、null 删键、未知字段保留、UTF-8 截断
// ---------------------------------------------------------------------------
void testValidationAndOrdering() {
    TempDir dir;
    g_stop_gate.reset();
    fs::create_directories(dir.path / "flows");
    const fs::path flow_path = dir.path / "flows" / "top.json";
    writeFile(flow_path, oi::station::configFileText(makeParamFlowJson()));
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path,
                     {makeStationCfg("top", "acquire.hold_stop", "cam_a", "flows/top.json")});
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";

    FakeClock clock;
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();
    options.clock = clock.fn();
    oi::station::StationServer server(paramsRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());

    httplib::Client cli("127.0.0.1", server.port());
    const std::string zhang = loginToken(cli, "zhang");
    const std::string zhang2 = loginToken(cli, "zhang");
    const std::string wang = loginToken(cli, "wang");
    const std::string kUrl = "/api/v1/stations/top/flow/params";
    const std::string kLock = "/api/v1/stations/top/flow/lock";
    std::string rev = flowRev(cli, "top");

    // 鉴权：无效令牌 401；viewer 403。
    checkError(cli.Put(kUrl, withRev("bad-token", rev),
                       R"({"changes": [{"node": "p", "param": "limit", "value": 15}]})",
                       "application/json"),
               401, "Unauthenticated", "token_invalid", "invalid token");
    checkError(cli.Put(kUrl, withRev(wang, rev),
                       R"({"changes": [{"node": "p", "param": "limit", "value": 15}]})",
                       "application/json"),
               403, "PermissionDenied", "", "viewer cannot change params");

    // 工位不存在 404 station_not_found；流程文件不存在 404 file_not_found。
    checkError(cli.Put("/api/v1/stations/nope/flow/params", withRev(zhang, "x"),
                       R"({"changes": [{"node": "p", "param": "limit", "value": 15}]})",
                       "application/json"),
               404, "NotFound", "station_not_found", "unknown station");
    {
        const std::string saved_top = fileText(flow_path);
        fs::remove(flow_path);
        CHECK(statusOf(cli.Post(kLock, bearer(zhang), "", "application/json")) == 200);
        checkError(cli.Put(kUrl, withRev(zhang, rev),
                           R"({"changes": [{"node": "p", "param": "limit", "value": 15}]})",
                           "application/json"),
                   404, "NotFound", "file_not_found", "missing flow file");
        CHECK(statusOf(cli.Delete(kLock, bearer(zhang))) == 204);
        writeFile(flow_path, saved_top);
    }

    // 顺序 1：stopping 优先于锁和 If-Match。
    CHECK(statusOf(cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json")) == 200);
    g_stop_gate.arm();
    std::thread stopper([&] {
        httplib::Client c2("127.0.0.1", server.port());
        CHECK(statusOf(c2.Post("/api/v1/run/stop", bearer(zhang), "", "application/json")) == 200);
    });
    CHECK(g_stop_gate.waitEntered());
    // 没锁、没带 If-Match、正文非法 -> 必须报第 1 步 409 stopping。
    checkError(cli.Put(kUrl, bearer(zhang), "not-json", "application/json"), 409,
               "FailedPrecondition", "stopping", "stopping beats lock and body");
    g_stop_gate.release();
    stopper.join();

    // 顺序 2：锁优先于 If-Match 与 changes。
    checkError(cli.Put(kUrl, bearer(zhang), "not-json", "application/json"), 409,
               "FailedPrecondition", "lock_required", "lock_required beats If-Match");
    CHECK(statusOf(cli.Post(kLock, bearer(zhang2), "", "application/json")) == 200);
    auto res = cli.Put(kUrl, bearer(zhang), "not-json", "application/json");
    checkError(res, 409, "FailedPrecondition", "locked", "locked beats If-Match");
    CHECK(parseBody(res)["lock"]["user"] == "zhang");
    CHECK(statusOf(cli.Delete(kLock, bearer(zhang2))) == 204);
    CHECK(statusOf(cli.Post(kLock, bearer(zhang), "", "application/json")) == 200);

    // 顺序 2b：If-Match 优先于 changes。
    checkError(cli.Put(kUrl, bearer(zhang), "not-json", "application/json"), 428,
               "FailedPrecondition", "revision_required", "revision_required beats body");
    checkError(cli.Put(kUrl, withRev(zhang, "0000000000000000"), "not-json", "application/json"),
               412, "FailedPrecondition", "revision_mismatch", "revision_mismatch beats body");

    // 顺序 3：各种非法 changes -> 400（优先于运行中 needs_stop 和 flow_file_changed）。
    CHECK(statusOf(cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json")) == 200);
    checkError(cli.Put(kUrl, withRev(zhang, rev), R"({})", "application/json"), 400,
               "InvalidArgument", "", "missing changes");
    checkError(cli.Put(kUrl, withRev(zhang, rev), R"({"changes": []})", "application/json"), 400,
               "InvalidArgument", "", "empty changes");
    // 201 项 -> 400。
    Json too_many = Json::array();
    for (int k = 0; k < 201; ++k) {
        too_many.push_back({{"node", "p"}, {"param", "limit"}, {"value", 12}});
    }
    checkError(
        cli.Put(kUrl, withRev(zhang, rev), Json{{"changes", too_many}}.dump(), "application/json"),
        400, "InvalidArgument", "", "201 items");
    // 重复 (node, param) -> 400，带 node、param。
    res = cli.Put(kUrl, withRev(zhang, rev),
                  R"({"changes": [{"node": "p", "param": "limit", "value": 15},
                                  {"node": "p", "param": "limit", "value": 16}]})",
                  "application/json");
    checkError(res, 400, "InvalidArgument", "", "duplicate (node, param)");
    CHECK(parseBody(res)["error"]["node"] == "p" && parseBody(res)["error"]["param"] == "limit");
    // 不认识的节点 -> 400，带 node。
    res = cli.Put(kUrl, withRev(zhang, rev),
                  R"({"changes": [{"node": "p", "param": "model_path", "value": "b.onnx"},
                                  {"node": "nope", "param": "x", "value": 1}]})",
                  "application/json");
    checkError(res, 400, "InvalidArgument", "", "unknown node beats needs_stop");
    CHECK(parseBody(res)["error"]["node"] == "nope");
    // 不认识的参数 -> 400，带 node 和 param。
    res = cli.Put(kUrl, withRev(zhang, rev),
                  R"({"changes": [{"node": "p", "param": "no_such", "value": 1}]})",
                  "application/json");
    checkError(res, 400, "InvalidArgument", "", "unknown param");
    CHECK(parseBody(res)["error"]["node"] == "p" && parseBody(res)["error"]["param"] == "no_such");

    // 无改动（12 vs 12.0、未写参数给 null、同值 needs_stop 参数）：200，不写备份、不写审计。
    const std::size_t audits_before = countAudit(data_dir, "flow.params");
    res = cli.Put(kUrl, withRev(zhang, rev),
                  R"({"changes": [{"node": "p", "param": "limit", "value": 12.0},
                                  {"node": "p", "param": "offset", "value": null},
                                  {"node": "p", "param": "model_path", "value": "a.onnx"}]})",
                  "application/json");
    CHECK(res && res->status == 200);
    Json j = parseBody(res);
    CHECK(j["revision"] == rev && j["backup"].is_null() && j["applied"] == Json::array());
    CHECK(res && res->get_header_value("ETag") == "\"" + rev + "\"");
    CHECK(countAudit(data_dir, "flow.params") == audits_before);

    // 顺序 4：运行中改 needs_stop 参数和 side_effects 算子参数 -> 409
    // needs_stop（优先于值类型错）。
    res = cli.Put(kUrl, withRev(zhang, rev),
                  R"({"changes": [{"node": "p", "param": "model_path", "value": 12345}]})",
                  "application/json");
    checkError(res, 409, "FailedPrecondition", "needs_stop", "explicit needs_stop beats type");
    CHECK(parseBody(res)["error"]["node"] == "p" &&
          parseBody(res)["error"]["param"] == "model_path");

    res = cli.Put(kUrl, withRev(zhang, rev),
                  R"({"changes": [{"node": "plc", "param": "addr", "value": 200}]})",
                  "application/json");
    checkError(res, 409, "FailedPrecondition", "needs_stop", "side_effects implies needs_stop");
    CHECK(parseBody(res)["error"]["node"] == "plc" && parseBody(res)["error"]["param"] == "addr");

    // 顺序 6：类型不对 / 超出范围 -> 400，带 node 和 param。
    res = cli.Put(kUrl, withRev(zhang, rev),
                  R"({"changes": [{"node": "p", "param": "limit", "value": "bad"}]})",
                  "application/json");
    checkError(res, 400, "InvalidArgument", "", "bad param type");
    CHECK(parseBody(res)["error"]["node"] == "p" && parseBody(res)["error"]["param"] == "limit");

    res = cli.Put(kUrl, withRev(zhang, rev),
                  R"({"changes": [{"node": "p", "param": "limit", "value": 999}]})",
                  "application/json");
    checkError(res, 400, "InvalidArgument", "", "out of range");
    CHECK(parseBody(res)["error"]["node"] == "p" && parseBody(res)["error"]["param"] == "limit");

    // 算子 init() 报错不带参数名：只改该节点 1 个参数时 param 填那一个；改 2 个参数时不填 param。
    res = cli.Put(kUrl, withRev(zhang, rev),
                  R"({"changes": [{"node": "p", "param": "limit", "value": 99}]})",
                  "application/json");
    checkError(res, 400, "InvalidArgument", "", "init error with single param on node");
    CHECK(parseBody(res)["error"]["node"] == "p" && parseBody(res)["error"]["param"] == "limit");

    res = cli.Put(kUrl, withRev(zhang, rev),
                  R"({"changes": [{"node": "p", "param": "limit", "value": 99},
                                  {"node": "p", "param": "offset", "value": 1}]})",
                  "application/json");
    checkError(res, 400, "InvalidArgument", "", "init error with two params on node");
    CHECK(parseBody(res)["error"]["node"] == "p" && !parseBody(res)["error"].contains("param"));

    // UTF-8 长字符串（> 200 字节的中文）：写盘完整，审计日志截断到 <= 200 字节且不切断汉字。
    std::string long_zh;
    for (int k = 0; k < 80; ++k) long_zh += "汉";  // 240 字节
    res = cli.Put(
        kUrl, withRev(zhang, rev),
        Json{{"changes", Json::array({{{"node", "p"}, {"param", "note"}, {"value", long_zh}},
                                      {{"node", "p"}, {"param", "limit"}, {"value", nullptr}}})}}
            .dump(),
        "application/json");
    CHECK(res && res->status == 200);
    rev = parseBody(res)["revision"].get<std::string>();

    // 文件内容：保留 ui 与节点顺序，limit 已删，note 完整。
    const Json saved = Json::parse(fileText(flow_path));
    CHECK(saved["ui"]["zoom"] == 1.25);
    CHECK(saved["nodes"].size() == 2 && saved["nodes"][0]["id"] == "p" &&
          saved["nodes"][1]["id"] == "plc");
    CHECK(saved["nodes"][0]["ui"]["x"] == 100);
    CHECK(!saved["nodes"][0]["params"].contains("limit"));
    CHECK(saved["nodes"][0]["params"]["note"] == long_zh);

    const Json audit = lastAudit(data_dir, "flow.params");
    CHECK(audit["result"] == "ok" && audit["detail"]["changes"].size() == 2);
    const std::string logged_note = audit["detail"]["changes"][0]["new"].get<std::string>();
    CHECK(logged_note.size() <= 200 && logged_note.size() == 198 && isValidUtf8(logged_note));
    CHECK(audit["detail"]["changes"][0]["old"].is_null());
    CHECK(audit["detail"]["changes"][1]["old"] == 12 &&
          audit["detail"]["changes"][1]["new"].is_null());

    // 停机后删空 params（去掉 model_path 和 note）后仍保留空对象 {}。
    CHECK(statusOf(cli.Post("/api/v1/run/stop", bearer(zhang), "", "application/json")) == 200);
    res = cli.Put(kUrl, withRev(zhang, rev),
                  R"({"changes": [{"node": "p", "param": "model_path", "value": null},
                                  {"node": "p", "param": "note", "value": null}]})",
                  "application/json");
    CHECK(res && res->status == 200);
    const Json emptied = Json::parse(fileText(flow_path));
    CHECK(emptied["nodes"][0]["params"].is_object() && emptied["nodes"][0]["params"].empty());

    server.stop();
}

// ---------------------------------------------------------------------------
// 测试 2：运行中改阈值（多工位共用流程）、from_seq 精确切换、改回去与备份/审计/推送
// ---------------------------------------------------------------------------
void testLiveUpdateSharedAndRevert() {
    TempDir dir;
    g_bright_pixels.store(6);  // 示例流程：亮于 100 的像素有 6 个；max_count=10 判 PASS，=3 判 FAIL
    fs::create_directories(dir.path / "flows");
    const fs::path sample = fs::u8path(OI_CLI_TEST_DATA_DIR) / "count_bright.json";
    const fs::path shared_path = dir.path / "flows" / "shared.json";
    const fs::path back_path = dir.path / "flows" / "back.json";
    // 用规范格式写初始文件，便于最后验证“改了又改回去”与最早原文完全一致。
    const std::string initial_text = oi::station::configFileText(Json::parse(fileText(sample)));
    writeFile(shared_path, initial_text);
    writeFile(back_path, initial_text);
    const std::string init_rev = oi::station::contentRevision(initial_text);

    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path,
                     {makeStationCfg("top", "acquire.fake_run", "cam_a", "flows/shared.json"),
                      makeStationCfg("side", "acquire.fake_run", "cam_b", "flows/shared.json"),
                      makeStationCfg("back", "acquire.fake_run", "cam_c", "flows/back.json")});
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";

    FakeClock clock;
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();
    options.clock = clock.fn();
    oi::station::StationServer server(paramsRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    const int port = server.port();

    httplib::Client cli("127.0.0.1", port);
    const std::string zhang = loginToken(cli, "zhang");

    // 停机状态：GET /run 里 flow_revision 全为 null。
    Json run_before = parseBody(cli.Get("/api/v1/run"));
    CHECK(run_before["stations"].size() == 3);
    for (const auto& st : run_before["stations"]) CHECK(st["flow_revision"].is_null());

    // 启动前先连 WebSocket 收集所有 cycle 和 config_changed，确保从 seq=1 起不漏。
    auto ws = connectEvents(port);
    CHECK(ws->connect());
    CHECK(ws->send(R"({"type": "hello", "subscribe": {"results": true, "stats": false}})"));
    CHECK(nextMessageOfType(*ws, "welcome").is_object());

    std::mutex ws_mutex;
    std::map<std::string, std::vector<std::pair<std::uint64_t, std::string>>> cycles;
    std::vector<Json> config_events;
    std::atomic<bool> stop_ws{false};
    std::thread reader([&] {
        std::string msg;
        while (!stop_ws.load()) {
            const auto r = ws->read(msg);
            if (r == httplib::ws::Fail) break;
            if (r != httplib::ws::Text) continue;
            Json m = parseText(msg);
            if (m["type"] == "cycle") {
                std::lock_guard<std::mutex> lock(ws_mutex);
                cycles[m["station"].get<std::string>()].emplace_back(
                    m["seq"].get<std::uint64_t>(), m["outcome"].get<std::string>());
            } else if (m["type"] == "config_changed") {
                std::lock_guard<std::mutex> lock(ws_mutex);
                config_events.push_back(std::move(m));
            }
        }
    });

    CHECK(statusOf(cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json")) == 200);
    Json run_started = parseBody(cli.Get("/api/v1/run"));
    for (const auto& st : run_started["stations"]) CHECK(st["flow_revision"] == init_rev);

    // 等三个工位都至少跑出 5 件 PASS。
    CHECK(waitUntil([&] {
        std::lock_guard<std::mutex> lock(ws_mutex);
        return cycles["top"].size() >= 5 && cycles["side"].size() >= 5 &&
               cycles["back"].size() >= 5;
    }));

    // 锁定 top 的流程，把 max_count 从 10 改成 3（6 > 3 -> FAIL）。
    CHECK(statusOf(cli.Post("/api/v1/stations/top/flow/lock", bearer(zhang), "",
                            "application/json")) == 200);
    auto res = cli.Put("/api/v1/stations/top/flow/params", withRev(zhang, init_rev),
                       R"({"changes": [{"node": "count", "param": "max_count", "value": 3}]})",
                       "application/json");
    CHECK(res && res->status == 200);
    const Json r1 = parseBody(res);
    const std::string rev1 = r1["revision"].get<std::string>();
    CHECK(rev1 != init_rev && res->get_header_value("ETag") == "\"" + rev1 + "\"");
    CHECK(r1["shared_with"] == Json::array({"side"}));
    CHECK(r1["applied"].size() == 2 && r1["applied"][0]["station"] == "top" &&
          r1["applied"][1]["station"] == "side");
    const std::uint64_t top_from1 = r1["applied"][0]["from_seq"].get<std::uint64_t>();
    const std::uint64_t side_from1 = r1["applied"][1]["from_seq"].get<std::uint64_t>();
    CHECK(top_from1 >= 2 && side_from1 >= 2);
    const std::string backup1 = r1["backup"].get<std::string>();
    CHECK(fileText(data_dir / fs::u8path(backup1)) == initial_text);

    // GET /run：top、side 的 flow_revision 已更新，back 不变。
    const Json run_mid = parseBody(cli.Get("/api/v1/run"));
    CHECK(run_mid["stations"][0]["flow_revision"] == rev1);
    CHECK(run_mid["stations"][1]["flow_revision"] == rev1);
    CHECK(run_mid["stations"][2]["flow_revision"] == init_rev);

    // 等 top、side 在新参数下各跑至少 8 件。
    CHECK(waitUntil([&] {
        std::lock_guard<std::mutex> lock(ws_mutex);
        return !cycles["top"].empty() && cycles["top"].back().first >= top_from1 + 8 &&
               !cycles["side"].empty() && cycles["side"].back().first >= side_from1 + 8;
    }));

    // 改回去：max_count 改回 10（PASS）。
    clock.advance(std::chrono::seconds(1));
    res = cli.Put("/api/v1/stations/top/flow/params", withRev(zhang, rev1),
                  R"({"changes": [{"node": "count", "param": "max_count", "value": 10}]})",
                  "application/json");
    CHECK(res && res->status == 200);
    const Json r2 = parseBody(res);
    const std::string rev2 = r2["revision"].get<std::string>();
    CHECK(rev2 == init_rev);
    CHECK(fileText(shared_path) == initial_text);
    const std::string backup2 = r2["backup"].get<std::string>();
    CHECK(backup2 != backup1 && fs::exists(data_dir / fs::u8path(backup2)));
    const std::uint64_t top_from2 = r2["applied"][0]["from_seq"].get<std::uint64_t>();
    const std::uint64_t side_from2 = r2["applied"][1]["from_seq"].get<std::uint64_t>();
    CHECK(top_from2 > top_from1 && side_from2 > side_from1);

    CHECK(waitUntil([&] {
        std::lock_guard<std::mutex> lock(ws_mutex);
        return !cycles["top"].empty() && cycles["top"].back().first >= top_from2 + 5 &&
               !cycles["side"].empty() && cycles["side"].back().first >= side_from2 + 5 &&
               config_events.size() >= 2;
    }));

    CHECK(statusOf(cli.Post("/api/v1/run/stop", bearer(zhang), "", "application/json")) == 200);
    stop_ws.store(true);
    ws->close();
    reader.join();

    // 核对每件的 seq 连续且判定与 from_seq 严格一致。
    auto checkSeries = [](const std::vector<std::pair<std::uint64_t, std::string>>& seqs,
                          std::uint64_t f1, std::uint64_t f2) {
        CHECK(!seqs.empty());
        for (std::size_t i = 0; i < seqs.size(); ++i) {
            const std::uint64_t seq = seqs[i].first;
            CHECK(seq == i + 1);
            const std::string expect = (seq >= f1 && seq < f2) ? "fail" : "pass";
            CHECK(seqs[i].second == expect);
        }
    };
    checkSeries(cycles["top"], top_from1, top_from2);
    checkSeries(cycles["side"], side_from1, side_from2);
    for (std::size_t i = 0; i < cycles["back"].size(); ++i) {
        CHECK(cycles["back"][i].first == i + 1 && cycles["back"][i].second == "pass");
    }

    // 核对 config_changed 与审计日志。
    CHECK(config_events.size() == 2);
    if (config_events.size() >= 1) {
        CHECK(config_events[0]["what"] == "flow" &&
              config_events[0]["stations"] == Json::array({"top", "side"}) &&
              config_events[0]["revision"] == rev1 &&
              config_events[0]["applied"] == r1["applied"] && config_events[0]["by"] == "zhang");
    }
    const Json audit = lastAudit(data_dir, "flow.params");
    CHECK(audit["result"] == "ok" && audit["target"] == "top" &&
          audit["detail"]["old_revision"] == rev1 && audit["detail"]["new_revision"] == rev2 &&
          audit["detail"]["backup"] == backup2 && audit["detail"]["applied"] == r2["applied"] &&
          audit["detail"]["changes"][0]["old"] == 3 && audit["detail"]["changes"][0]["new"] == 10);

    // 停机以后 flow_revision 回到 null。
    const Json run_after = parseBody(cli.Get("/api/v1/run"));
    for (const auto& st : run_after["stations"]) CHECK(st["flow_revision"].is_null());

    server.stop();
}

// ---------------------------------------------------------------------------
// 测试 3：加载失败和写文件失败回滚（文件和正在跑的工位都不变）
// ---------------------------------------------------------------------------
void testRollbackOnLoadAndWriteFailure() {
    TempDir dir;
    g_bright_pixels.store(6);
    fs::create_directories(dir.path / "flows");
    const fs::path sample = fs::u8path(OI_CLI_TEST_DATA_DIR) / "count_bright.json";
    const fs::path flow_path = dir.path / "flows" / "top.json";
    const std::string initial_text = oi::station::configFileText(Json::parse(fileText(sample)));
    writeFile(flow_path, initial_text);
    const std::string init_rev = oi::station::contentRevision(initial_text);

    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path,
                     {makeStationCfg("top", "acquire.fake_run", "cam_a", "flows/top.json")});
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";
    fs::create_directories(data_dir);
    // 把 backups 占成普通文件，使 writeBackup 跨平台稳定失败（模拟写盘失败）。
    writeFile(data_dir / "backups", "blocker");

    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();
    oi::station::StationServer server(paramsRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());

    httplib::Client cli("127.0.0.1", server.port());
    const std::string zhang = loginToken(cli, "zhang");
    CHECK(statusOf(cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json")) == 200);
    CHECK(statusOf(cli.Post("/api/v1/stations/top/flow/lock", bearer(zhang), "",
                            "application/json")) == 200);

    // 1. 加载失败（threshold=300 超出 [0, 255]）：文件和运行中均不变。
    checkError(cli.Put("/api/v1/stations/top/flow/params", withRev(zhang, init_rev),
                       R"({"changes": [{"node": "count", "param": "threshold", "value": 300}]})",
                       "application/json"),
               400, "InvalidArgument", "", "load failure");
    CHECK(fileText(flow_path) == initial_text);

    // 2. 写文件/备份失败（把 max_count 改成 3 原本会判 FAIL）：返回 500，文件和运行中都不变。
    checkError(cli.Put("/api/v1/stations/top/flow/params", withRev(zhang, init_rev),
                       R"({"changes": [{"node": "count", "param": "max_count", "value": 3}]})",
                       "application/json"),
               500, "Internal", "", "backup/write failure");
    CHECK(fileText(flow_path) == initial_text);
    CHECK(parseBody(cli.Get("/api/v1/run"))["stations"][0]["flow_revision"] == init_rev);

    // 等后面再跑几件，确认没有出现 FAIL（全按旧值 max_count=10 判 PASS）。
    const std::uint64_t before_cycles = cyclesOf(parseBody(cli.Get("/api/v1/run")), 0);
    CHECK(waitUntil(
        [&] { return cyclesOf(parseBody(cli.Get("/api/v1/run")), 0) >= before_cycles + 10; }));
    const Json run_now = parseBody(cli.Get("/api/v1/run"));
    CHECK(run_now["stations"][0]["total"]["fail_count"] == 0);
    CHECK(run_now["stations"][0]["total"]["pass_count"] >= 10);

    CHECK(statusOf(cli.Post("/api/v1/run/stop", bearer(zhang), "", "application/json")) == 200);
    server.stop();
}

// ---------------------------------------------------------------------------
// 测试 4：运行中外部改流程文件（flow_file_changed）与停机改参数（含 needs_stop）
// ---------------------------------------------------------------------------
void testExternalFileChangeAndStoppedEdit() {
    TempDir dir;
    g_bright_pixels.store(6);
    fs::create_directories(dir.path / "flows");
    const fs::path flow_path = dir.path / "flows" / "top.json";
    writeFile(flow_path, oi::station::configFileText(makeParamFlowJson()));
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path,
                     {makeStationCfg("top", "acquire.fake_run", "cam_a", "flows/top.json")});
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";

    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();
    oi::station::StationServer server(paramsRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());

    httplib::Client cli("127.0.0.1", server.port());
    const std::string zhang = loginToken(cli, "zhang");
    CHECK(statusOf(cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json")) == 200);
    CHECK(statusOf(cli.Post("/api/v1/stations/top/flow/lock", bearer(zhang), "",
                            "application/json")) == 200);

    // 外部直接改写磁盘上的流程文件。
    Json modified = makeParamFlowJson();
    modified["nodes"][0]["params"]["limit"] = 20;
    const std::string ext_text = oi::station::configFileText(modified);
    writeFile(flow_path, ext_text);
    const std::string ext_rev = flowRev(cli, "top");
    CHECK(ext_rev == oi::station::contentRevision(ext_text));

    // 带最新的磁盘版本号去改，且同时犯第 6 步超范围错 -> 必须报第 5 步 409 flow_file_changed。
    checkError(cli.Put("/api/v1/stations/top/flow/params", withRev(zhang, ext_rev),
                       R"({"changes": [{"node": "p", "param": "limit", "value": 999}]})",
                       "application/json"),
               409, "FailedPrecondition", "flow_file_changed",
               "flow_file_changed beats step 6 range error");

    // 停止运行后再改：停机时连 needs_stop 参数也能改，applied 为空，下次开始用新值。
    CHECK(statusOf(cli.Post("/api/v1/run/stop", bearer(zhang), "", "application/json")) == 200);
    auto res = cli.Put("/api/v1/stations/top/flow/params", withRev(zhang, ext_rev),
                       R"({"changes": [{"node": "p", "param": "model_path", "value": "b.onnx"},
                                       {"node": "p", "param": "limit", "value": 2}]})",
                       "application/json");
    CHECK(res && res->status == 200);
    const Json r = parseBody(res);
    CHECK(r["applied"] == Json::array());
    const std::string stopped_rev = r["revision"].get<std::string>();

    // 重新开始后：flow_revision 与新文件一致，且按新值 limit=2（5 > 2 -> FAIL）运行，又能在线改。
    CHECK(statusOf(cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json")) == 200);
    CHECK(parseBody(cli.Get("/api/v1/run"))["stations"][0]["flow_revision"] == stopped_rev);
    CHECK(waitUntil([&] {
        return parseBody(cli.Get("/api/v1/run"))["stations"][0]["total"]["fail_count"] >= 3;
    }));
    res = cli.Put("/api/v1/stations/top/flow/params", withRev(zhang, stopped_rev),
                  R"({"changes": [{"node": "p", "param": "limit", "value": 15}]})",
                  "application/json");
    CHECK(res && res->status == 200 && parseBody(res)["applied"].size() == 1);

    CHECK(statusOf(cli.Post("/api/v1/run/stop", bearer(zhang), "", "application/json")) == 200);
    server.stop();
}

// ---------------------------------------------------------------------------
// 测试 5：一边不停改参数、一边反复开始和停止运行（无死锁、TSan 无报告、最终文件一致）
// ---------------------------------------------------------------------------
void testConcurrentStartStopAndParamsStress() {
    TempDir dir;
    g_bright_pixels.store(6);
    fs::create_directories(dir.path / "flows");
    const fs::path sample = fs::u8path(OI_CLI_TEST_DATA_DIR) / "count_bright.json";
    const fs::path flow_path = dir.path / "flows" / "top.json";
    writeFile(flow_path, oi::station::configFileText(Json::parse(fileText(sample))));
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path,
                     {makeStationCfg("top", "acquire.fake_run", "cam_a", "flows/top.json")});
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";

    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();
    oi::station::StationServer server(paramsRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    const int port = server.port();

    httplib::Client setup_cli("127.0.0.1", port);
    const std::string zhang = loginToken(setup_cli, "zhang");
    const std::string li = loginToken(setup_cli, "li");
    CHECK(statusOf(setup_cli.Post("/api/v1/stations/top/flow/lock", bearer(zhang), "",
                                  "application/json")) == 200);

    std::atomic<bool> done{false};
    std::string last_ok_rev = flowRev(setup_cli, "top");
    int last_ok_val = 10;
    int ok_count = 0;

    std::thread toggle_thread([&] {
        httplib::Client c("127.0.0.1", port);
        for (int round = 0; round < 20; ++round) {
            c.Post("/api/v1/run/start", bearer(li), "", "application/json");
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            c.Post("/api/v1/run/stop", bearer(li), "", "application/json");
        }
        done.store(true);
    });

    std::thread edit_thread([&] {
        httplib::Client c("127.0.0.1", port);
        int iter = 0;
        while (!done.load() || ok_count < 10) {
            const int val = 1 + (iter++ % 30);
            const std::string rev = flowRev(c, "top");
            const auto res = c.Put(
                "/api/v1/stations/top/flow/params", withRev(zhang, rev),
                Json{{"changes",
                      Json::array({{{"node", "count"}, {"param", "max_count"}, {"value", val}}})}}
                    .dump(),
                "application/json");
            CHECK(res != nullptr);
            if (res && res->status == 200) {
                const Json j = parseBody(res);
                last_ok_rev = j["revision"].get<std::string>();
                last_ok_val = val;
                ++ok_count;
            } else if (res) {
                // 允许的瞬态冲突只有 stopping（正在停止）。
                CHECK(res->status == 409 && parseBody(res)["error"]["reason"] == "stopping");
            }
            if (iter > 300) break;
        }
    });

    toggle_thread.join();
    edit_thread.join();

    // 全部停稳后核对：磁盘上的文件内容和版本号与最后一次成功的 200 返回完全一致。
    CHECK(statusOf(setup_cli.Post("/api/v1/run/stop", bearer(li), "", "application/json")) == 200);
    CHECK(ok_count >= 10);
    const std::string final_text = fileText(flow_path);
    CHECK(oi::station::contentRevision(final_text) == last_ok_rev);
    const Json final_json = Json::parse(final_text);
    CHECK(final_json["nodes"][0]["params"]["max_count"] == last_ok_val);

    server.stop();
}

}  // namespace

int main() {
    RUN_TEST(testValidationAndOrdering);
    RUN_TEST(testLiveUpdateSharedAndRevert);
    RUN_TEST(testRollbackOnLoadAndWriteFailure);
    RUN_TEST(testExternalFileChangeAndStoppedEdit);
    RUN_TEST(testConcurrentStartStopAndParamsStress);
    if (g_failures.load() == 0) std::cout << "all flow params tests passed\n";
    return g_failures.load();
}
