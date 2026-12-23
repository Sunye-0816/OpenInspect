// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务运行测试共用的部分（test_run.cpp、test_events.cpp、test_locks.cpp、test_replace.cpp）：
// 检查宏，假相机驱动 acquire.fake_run，示例插件的亮点计数流程组成的工位文件，假时钟，
// 调 HTTP 接口、连 WebSocket、解析第 5 节图像消息的小工具。
// 都写成 inline，用不到的不会引起“没用到的函数”警告。
#pragma once

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "api_json.h"
#include "oi/camera.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"
#include "password_hash.h"
#include "users_file.h"

#ifndef OI_TEST_PLUGIN_PATH
#error "OI_TEST_PLUGIN_PATH must be defined by CMake"
#endif
#ifndef OI_CLI_TEST_DATA_DIR
#error "OI_CLI_TEST_DATA_DIR must be defined by CMake"
#endif

namespace station_test {

namespace fs = std::filesystem;
using oi::station::Json;

inline std::atomic<int> g_failures{0};

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            g_failures.fetch_add(1);                                                   \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// 跑一个测试函数。先写名字，崩了看得出是哪一个；没接住的异常算失败，写出原因（Windows 上没人接的
// 异常只留下一个退出码 0xc0000409）。
inline void runTest(const char* name, void (*test)()) {
    std::cerr << "-- " << name << "\n";
    try {
        test();
    } catch (const std::exception& e) {
        g_failures.fetch_add(1);
        std::cerr << name << ": unexpected exception: " << e.what() << "\n";
    }
}
#define RUN_TEST(test) runTest(#test, test)

// ---------------------------------------------------------------------------
// 假相机驱动 acquire.fake_run：id 为 "missing" 的相机打不开，别的每 2 毫秒给一帧 40 × 30 的 U8 图，
// 像素是 pixelAt(x, y)（都不超过 96），第一行前 g_bright_pixels 个像素改成 200。示例流程数亮于
// 100 的像素，不超过 10 个是 PASS。设参数 "Broken" 失败。
// ---------------------------------------------------------------------------

inline constexpr int kFrameWidth = 40;
inline constexpr int kFrameHeight = 30;
inline constexpr std::uint64_t kFirstFrameId = 101;  // 帧号和检测序号错开，测试能分清
inline std::atomic<int> g_bright_pixels{0};

inline int pixelAt(int x, int y) { return (x * 3 + y * 7) % 97; }

inline oi::Image makeFrame() {
    oi::Image image = oi::Image::allocate(kFrameWidth, kFrameHeight, 1, oi::PixelDepth::kU8);
    for (int y = 0; y < image.height; ++y) {
        std::uint8_t* row = image.data.get() + static_cast<std::size_t>(y) * image.stride;
        for (int x = 0; x < image.width; ++x) row[x] = static_cast<std::uint8_t>(pixelAt(x, y));
    }
    const int bright = g_bright_pixels.load();
    for (int x = 0; x < bright && x < image.width; ++x)
        image.data[static_cast<std::size_t>(x)] = 200;
    image.timestamp_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count();
    return image;
}

class RunCamera final : public oi::ICamera {
public:
    explicit RunCamera(std::string id) : id_(std::move(id)) {}

    oi::CameraDeviceInfo device() const override {
        oi::CameraDeviceInfo info;
        info.id = id_;
        info.transport = "sim";
        return info;
    }
    oi::Status setFeature(const std::string& name, const std::string&) override {
        if (name == "Broken") return oi::Status(oi::StatusCode::kInvalidArgument, "no Broken");
        return oi::Status::Ok();
    }
    oi::Status getFeature(const std::string&, std::string*) override {
        return oi::Status(oi::StatusCode::kNotFound, "no features");
    }
    oi::Status executeCommand(const std::string& name) override {
        return oi::Status(oi::StatusCode::kNotFound, "no command " + name);
    }
    oi::Status start() override {
        started_ = true;
        return oi::Status::Ok();
    }
    oi::Status stop() override {
        started_ = false;
        return oi::Status::Ok();
    }
    oi::Status grab(int, oi::Frame* out) override {
        if (!started_) return oi::Status(oi::StatusCode::kFailedPrecondition, "not started");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        out->frame_id = next_frame_id_++;
        out->image = makeFrame();
        out->image.camera_id = id_;
        return oi::Status::Ok();
    }

private:
    std::string id_;
    bool started_ = false;
    std::uint64_t next_frame_id_ = kFirstFrameId;
};

class RunDriver final : public oi::ICameraDriver {
public:
    oi::CameraDriverInfo info() const override {
        oi::CameraDriverInfo info;
        info.name = "acquire.fake_run";
        info.version = "1.0.0";
        info.license = "Apache-2.0";
        info.summary = "fake cameras for oi_station run tests";
        return info;
    }
    bool available() const override { return true; }
    oi::Status enumerate(std::vector<oi::CameraDeviceInfo>* out) override {
        out->clear();
        return oi::Status::Ok();
    }
    oi::Status open(const oi::CameraOpenSpec& spec, std::unique_ptr<oi::ICamera>* out) override {
        if (spec.id == "missing") {
            return oi::Status(oi::StatusCode::kUnavailable, "camera missing is not connected");
        }
        *out = std::make_unique<RunCamera>(spec.id);
        return oi::Status::Ok();
    }
};

inline std::unique_ptr<oi::ICameraDriver> makeRunDriver() { return std::make_unique<RunDriver>(); }

// ---------------------------------------------------------------------------
// 工具
// ---------------------------------------------------------------------------

// 测试自己拨的时钟。服务里的锁、令牌、审计日志、备份的文件名都用它。
class FakeClock {
public:
    using TimePoint = std::chrono::system_clock::time_point;
    TimePoint now() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return now_;
    }
    void advance(std::chrono::seconds d) {
        std::lock_guard<std::mutex> lock(mutex_);
        now_ += d;
    }
    std::function<TimePoint()> fn() {
        return [this] { return now(); };
    }

private:
    mutable std::mutex mutex_;
    TimePoint now_{std::chrono::hours(491000)};  // 2026 年，整点
};

struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        path = fs::temp_directory_path() /
               fs::u8path("oi_station_运行_" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

inline void writeFile(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

inline std::string fileText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// 一个工位：示例流程，假相机，等帧和重连都用最短的间隔，停止得快。
inline Json station(const std::string& id, const std::string& camera) {
    Json cam;
    cam["driver"] = "acquire.fake_run";
    cam["id"] = camera;
    Json s;
    s["id"] = id;
    s["flow"] = (fs::u8path(OI_CLI_TEST_DATA_DIR) / "count_bright.json").u8string();
    s["cameras"] = Json::array({cam});
    s["grab_timeout_ms"] = 100;
    s["reconnect_interval_ms"] = 100;
    return s;
}

inline void writeStationFile(const fs::path& path, const std::vector<Json>& stations) {
    Json j;
    j["format"] = "openinspect.station";
    j["version"] = 1;
    j["name"] = "运行测试";
    j["stations"] = stations;
    writeFile(path, j.dump(2));
}

inline bool waitUntil(const std::function<bool()>& pred, int timeout_ms = 10000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

inline std::uint64_t cyclesOf(const Json& run, std::size_t index) {
    const Json& stations = run["stations"];
    if (!stations.is_array() || stations.size() <= index) return 0;
    const Json& cycles = stations[index]["total"]["cycles"];
    return cycles.is_number_unsigned() ? cycles.get<std::uint64_t>() : 0;
}

inline oi::Registry& testRegistry() {
    static oi::Registry registry;
    static const bool loaded = [] {
        oi::PluginLoader loader;
        CHECK(loader.load(OI_TEST_PLUGIN_PATH, registry).ok());
        CHECK(registry.addCameraDriver(&makeRunDriver).ok());
        return true;
    }();
    (void)loaded;
    return registry;
}

inline Json parseBody(const httplib::Result& res) {
    if (!res) return Json();
    Json j = Json::parse(res->body, nullptr, false);
    return j.is_discarded() ? Json() : j;
}

inline void checkError(const httplib::Result& res, int http_status, const std::string& code,
                       const std::string& reason, const std::string& what) {
    const int failures_before = g_failures.load();
    CHECK(res);
    if (!res) {
        std::cerr << "  (" << what << ": no response)\n";
        return;
    }
    CHECK(res->status == http_status);
    Json j = parseBody(res);
    CHECK(j.is_object() && j["error"]["code"] == code);
    if (reason.empty()) {
        CHECK(j.is_object() && !j["error"].contains("reason"));
    } else {
        CHECK(j.is_object() && j["error"]["reason"] == reason);
    }
    if (g_failures.load() != failures_before) {
        std::cerr << "  (" << what << ": HTTP " << res->status << " " << res->body << ")\n";
    }
}

inline httplib::Headers bearer(const std::string& token) {
    return httplib::Headers{{"Authorization", "Bearer " + token}};
}

inline void writeUsersFile(const fs::path& path) {
    oi::station::Argon2Params cheap;  // 便宜的参数，测试跑得快
    cheap.memory_kib = 8;
    cheap.passes = 1;
    cheap.lanes = 1;
    oi::station::UsersFile file;
    for (const auto& u : {std::make_pair(std::string("zhang"), oi::station::Role::kEngineer),
                          std::make_pair(std::string("wang"), oi::station::Role::kViewer),
                          std::make_pair(std::string("li"), oi::station::Role::kAdmin)}) {
        oi::station::UserAccount account;
        account.name = u.first;
        account.role = u.second;
        CHECK(oi::station::hashPassword(u.first + "-password", cheap, &account.password_hash).ok());
        file.users.push_back(account);
    }
    CHECK(oi::station::saveUsersFile(path.u8string(), file).ok());
}

inline std::string loginToken(httplib::Client& cli, const std::string& user) {
    Json body;
    body["user"] = user;
    body["password"] = user + "-password";
    Json j = parseBody(cli.Post("/api/v1/auth/login", body.dump(), "application/json"));
    return j.is_object() && j["token"].is_string() ? j["token"].get<std::string>() : "";
}

inline std::vector<Json> readAuditFile(const fs::path& path) {
    std::vector<Json> entries;
    std::ifstream in(path, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) entries.push_back(Json::parse(line, nullptr, false));
    return entries;
}

// 第 5 节的消息：魔数、头的字节数（8 + N 是 8 的倍数）、头 JSON、像素。
struct ImageMessage {
    bool ok = false;
    Json header;
    std::string pixels;
};

inline ImageMessage parseImageBytes(const std::string& body) {
    ImageMessage m;
    if (body.size() < 8 || body.compare(0, 4, "OIIM") != 0) return m;
    std::uint32_t n = 0;
    for (int i = 0; i < 4; ++i) {
        n |= static_cast<std::uint32_t>(static_cast<unsigned char>(body[4 + i])) << (8 * i);
    }
    if ((8 + n) % 8 != 0 || body.size() < 8 + std::size_t{n}) return m;
    m.header = Json::parse(body.substr(8, n), nullptr, false);
    m.pixels = body.substr(8 + n);
    m.ok = m.header.is_object();
    return m;
}

// HTTP 取的整张缩小图、原图局部。
inline ImageMessage parseImageMessage(const httplib::Result& res) {
    if (!res || res->status != 200 ||
        res->get_header_value("Content-Type") != "application/octet-stream") {
        return ImageMessage();
    }
    return parseImageBytes(res->body);
}

inline int pixel(const ImageMessage& m, int x, int y) {
    const int width = m.header["width"].get<int>();
    return static_cast<unsigned char>(m.pixels[static_cast<std::size_t>(y * width + x)]);
}

// ---------------------------------------------------------------------------
// WebSocket
// ---------------------------------------------------------------------------

using WsClient = httplib::ws::WebSocketClient;

inline Json parseText(const std::string& text) {
    Json j = Json::parse(text, nullptr, false);
    return j.is_discarded() ? Json() : j;
}

// 读一条消息，最多等到 deadline；超时或者连接断了返回 Fail。
inline httplib::ws::ReadResult readUntil(WsClient& ws, std::string* msg,
                                         std::chrono::steady_clock::time_point deadline) {
    while (std::chrono::steady_clock::now() < deadline) {
        const httplib::ws::ReadResult r = ws.read(*msg);
        if (r != httplib::ws::Timeout) return r;
    }
    return httplib::ws::Fail;
}

// 读到下一条 type 的文本消息，跳过别的消息；10 秒内没有时返回 null。
inline Json nextMessageOfType(WsClient& ws, const std::string& type) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    std::string msg;
    while (true) {
        const httplib::ws::ReadResult r = readUntil(ws, &msg, deadline);
        if (r == httplib::ws::Fail) return Json();
        if (r != httplib::ws::Text) continue;
        Json j = parseText(msg);
        if (j["type"] == type) return j;
    }
}

inline std::unique_ptr<WsClient> connectEvents(int port, const httplib::Headers& headers = {}) {
    auto ws = std::make_unique<WsClient>(
        "ws://127.0.0.1:" + std::to_string(port) + "/api/v1/events", headers);
    ws->set_read_timeout(std::chrono::milliseconds(100));
    return ws;
}

}  // namespace station_test
