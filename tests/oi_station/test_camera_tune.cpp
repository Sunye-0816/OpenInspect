// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 调曝光（docs/api/service-api.md 3.31，任务 042）：真的服务加下面的模拟相机
// acquire.fake_tune。它像真相机一样关掉再打开还记得参数，所以查得出放开以后有没有改回原值。
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "camera_tuner.h"
#include "run_test_support.h"
#include "station_server.h"

namespace {

using namespace station_test;
using namespace oi::station;
using oi::StatusCode;
using Clock = std::chrono::steady_clock;

// 一台通着电的模拟相机。带触发选择器的，TriggerMode、TriggerSource 每个选择器各有一份。
struct Device {
    std::map<std::string, std::string> regs;
    bool open = false;
    bool lost = false;      // 不答话了
    bool no_image = false;  // 收下触发，不出图
    int refuse_gain = 0;    // 不让改增益
    int shots = 0;
};
std::mutex g_mutex;
std::map<std::string, Device> g_devices;

const std::map<std::string, std::string> kModern = {{"ExposureTime", "5000"},
                                                    {"ExposureAuto", "Off"},
                                                    {"Gain", "1.5"},
                                                    {"GainAuto", "Continuous"},
                                                    {"TriggerSelector", "FrameStart"},
                                                    {"TriggerMode.AcquisitionStart", "Off"},
                                                    {"TriggerSource.AcquisitionStart", "Line2"},
                                                    {"TriggerMode.FrameStart", "On"},
                                                    {"TriggerSource.FrameStart", "Line1"}};

void resetDevices() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_devices.clear();
    g_devices["modern"].regs = kModern;
    g_devices["second"].regs = kModern;
    g_devices["old"].regs = {{"ExposureTimeAbs", "3000"},
                             {"GainRaw", "4"},
                             {"TriggerMode", "Off"},
                             {"TriggerSource", "Line1"}};
    g_devices["plain"].regs = {{"TriggerMode", "Off"}, {"TriggerSource", "Software"}};
}

template <typename Fn>
auto withDevice(const std::string& id, Fn fn) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return fn(g_devices[id]);
}
std::map<std::string, std::string> regsOf(const std::string& id) {
    return withDevice(id, [](Device& d) { return d.regs; });
}
bool isOpen(const std::string& id) {
    return withDevice(id, [](Device& d) { return d.open; });
}

class TuneCamera final : public oi::ICamera {
public:
    explicit TuneCamera(std::string id) : id_(std::move(id)) {}
    ~TuneCamera() override {
        withDevice(id_, [](Device& d) { return d.open = false; });
    }

    oi::CameraDeviceInfo device() const override { return {}; }
    oi::Status setFeature(const std::string& name, const std::string& value) override {
        return withDevice(id_, [&](Device& d) -> oi::Status {
            if (d.lost) return {StatusCode::kUnavailable, "no answer"};
            const std::string key = keyOf(d, name);
            if (name == "TriggerSelector" && d.regs.count("TriggerMode." + value) == 0) {
                return {
                    d.regs.count(name) != 0 ? StatusCode::kInvalidArgument : StatusCode::kNotFound,
                    "no selector " + value};
            }
            if (d.regs.count(key) == 0) return {StatusCode::kNotFound, "no feature " + name};
            const bool automatic = (name == "ExposureTime" && d.regs["ExposureAuto"] != "Off") ||
                                   (name == "Gain" && d.regs["GainAuto"] != "Off");
            if (automatic || (name == "Gain" && d.refuse_gain != 0)) {
                return {StatusCode::kFailedPrecondition, name + " is locked"};
            }
            if (name == "GainRaw" && value.find('.') != std::string::npos) {
                return {StatusCode::kInvalidArgument, "GainRaw expects an integer"};
            }
            d.regs[key] = value;
            return {};
        });
    }
    oi::Status getFeature(const std::string& name, std::string* value) override {
        return withDevice(id_, [&](Device& d) -> oi::Status {
            if (d.lost) return {StatusCode::kUnavailable, "no answer"};
            const auto it = d.regs.find(keyOf(d, name));
            if (it == d.regs.end()) return {StatusCode::kNotFound, "no feature " + name};
            *value = it->second;
            return {};
        });
    }
    oi::Status getFeatureRange(const std::string& name, oi::CameraFeatureRange* out) override {
        // 老相机的驱动取不到曝光的范围。
        if (name == "ExposureTimeAbs") return oi::ICamera::getFeatureRange(name, out);
        if (name == "GainRaw") {
            *out = {0.0, 10.0, 1.0, ""};
        } else if (name == "ExposureTime") {
            *out = {20.0, 60000000.0, 10.0, "us"};
        } else {
            *out = {0.0, HUGE_VAL, 0.0, "dB"};
        }
        return {};
    }
    oi::Status executeCommand(const std::string&) override {
        std::string exposure = "0";
        (void)getFeature("ExposureTime", &exposure);
        return withDevice(id_, [&](Device& d) -> oi::Status {
            if (d.lost) return {StatusCode::kUnavailable, "no answer"};
            ++d.shots;
            if (!d.no_image) due_ = Clock::now() + std::chrono::microseconds(std::stol(exposure));
            return {};
        });
    }
    oi::Status start() override {
        due_ = Clock::time_point::max();
        return {};
    }
    oi::Status stop() override { return {}; }
    oi::Status grab(int timeout_ms, oi::Frame* out) override {
        if (withDevice(id_, [](Device& d) { return d.lost; })) {
            return {StatusCode::kUnavailable, "camera unplugged"};
        }
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        std::this_thread::sleep_until(std::min(due_, deadline));
        if (Clock::now() < due_) return {StatusCode::kDeadlineExceeded, "no frame"};
        due_ = Clock::time_point::max();
        out->image = oi::Image::allocate(8, 4, 1, oi::PixelDepth::kU8);
        std::memset(out->image.data.get(), 51, out->image.stride * 4);  // 0.2
        for (int x = 0; x < 8; ++x) out->image.data[x] = 255;           // 四分之一过曝
        return {};
    }

private:
    static std::string keyOf(Device& d, const std::string& name) {
        const bool per_selector = name == "TriggerMode" || name == "TriggerSource";
        return per_selector && d.regs.count("TriggerSelector") != 0
                   ? name + "." + d.regs["TriggerSelector"]
                   : name;
    }

    std::string id_;
    Clock::time_point due_ = Clock::time_point::max();
};

class TuneDriver final : public oi::ICameraDriver {
public:
    oi::CameraDriverInfo info() const override {
        return {"acquire.fake_tune", "1.0.0", "Apache-2.0", "fake cameras for the tuning tests"};
    }
    bool available() const override { return true; }
    oi::Status enumerate(std::vector<oi::CameraDeviceInfo>* out) override {
        out->clear();
        return {};
    }
    oi::Status open(const oi::CameraOpenSpec& spec, std::unique_ptr<oi::ICamera>* out) override {
        return withDevice(spec.id, [&](Device& d) -> oi::Status {
            if (d.regs.empty() || d.lost) return {StatusCode::kNotFound, "no camera " + spec.id};
            if (d.open) return {StatusCode::kUnavailable, spec.id + " is already open"};
            d.open = true;
            *out = std::make_unique<TuneCamera>(spec.id);
            return {};
        });
    }
};
std::unique_ptr<oi::ICameraDriver> makeTuneDriver() { return std::make_unique<TuneDriver>(); }

Json tuneStation(const std::string& id, const std::string& camera) {
    Json s = station(id, camera);
    s["cameras"][0]["driver"] = "acquire.fake_tune";
    return s;
}
Json feature(const std::string& name, const std::string& value) {
    return Json{{"name", name}, {"value", value}};
}

// 一个服务和两个工程师、一个只能看的。
struct Fixture {
    TempDir dir;
    std::unique_ptr<StationServer> server;
    std::unique_ptr<httplib::Client> cli;
    httplib::Headers eng;
    httplib::Headers other;
    httplib::Headers viewer;

    explicit Fixture(std::chrono::milliseconds idle = std::chrono::seconds(30)) {
        resetDevices();
        std::vector<Json> stations = {tuneStation("top", "modern"), tuneStation("old", "old"),
                                      tuneStation("plain", "plain"), tuneStation("none", "gone")};
        stations[0]["cameras"][0]["features"] =
            Json::array({feature("ExposureTime", "8000"), feature("Gain", "2")});
        stations[0]["cameras"][0]["features"].insert(
            stations[0]["cameras"][0]["features"].begin() + 1, feature("GainAuto", "Off"));
        // 两台相机的工位要写格式版本 2。
        Json pair = tuneStation("pair", "modern");
        pair["cameras"][0]["input"] = "image";
        pair["cameras"].push_back(
            Json{{"input", "side"}, {"driver", "acquire.fake_tune"}, {"id", "second"}});
        write("station.json", stations);
        stations = {pair};
        write("pair.json", stations);
        writeUsersFile(dir.path / "users.json");
        start("station.json", idle);
    }
    void write(const std::string& name, const std::vector<Json>& stations) {
        Json j = {{"format", "openinspect.station"}, {"version", 2}, {"stations", stations}};
        writeFile(dir.path / name, j.dump(2));
    }
    void start(const std::string& station_file, std::chrono::milliseconds idle) {
        StationServerOptions opts;
        opts.station_file = (dir.path / station_file).u8string();
        opts.data_dir = dir.path.u8string();
        opts.users_file = (dir.path / "users.json").u8string();
        opts.camera_tune_idle = idle;
        opts.lock_sweep_interval = std::chrono::milliseconds(20);
        server = std::make_unique<StationServer>(testRegistry(), opts);
        CHECK(server->start("127.0.0.1", 0).ok());
        cli = std::make_unique<httplib::Client>("127.0.0.1", server->port());
        eng = bearer(loginToken(*cli, "zhang"));
        other = bearer(loginToken(*cli, "li"));
        viewer = bearer(loginToken(*cli, "wang"));
    }

    static std::string url(const std::string& id, const std::string& tune = "") {
        return "/api/v1/stations/" + id + "/camera/tune" + (tune.empty() ? "" : "/" + tune);
    }
    httplib::Result open(const std::string& id, const httplib::Headers& who,
                         const std::string& body = "") {
        return body.empty() ? cli->Post(url(id), who)
                            : cli->Post(url(id), who, body, "application/json");
    }
    // 打开成功，返回编号。
    std::string opened(const std::string& id) {
        const Json j = parseBody(open(id, eng));
        CHECK(j["id"].is_string());
        return j["id"].is_string() ? j["id"].get<std::string>() : "";
    }
    httplib::Result set(const std::string& id, const std::string& tune, const Json& body) {
        return cli->Put(url(id, tune), eng, body.dump(), "application/json");
    }
    httplib::Result shoot(const std::string& id, const std::string& tune,
                          const std::string& query = "") {
        return cli->Post(url(id, tune) + "/shot" + query, eng);
    }
    int close(const std::string& id, const std::string& tune) {
        const auto res = cli->Delete(url(id, tune), eng);
        return res ? res->status : 0;
    }
};

bool isNear(const Json& value, double want) {
    return value.is_number() && std::fabs(value.get<double>() - want) < 1e-9;
}

// 从打开到存好放开：值、范围、自动、拍的图，放开以后都是调之前的。
void testTune() {
    Fixture f;
    checkError(f.open("top", {}), 403, "PermissionDenied", "", "no token");
    checkError(f.open("top", f.viewer), 403, "PermissionDenied", "", "viewer");
    checkError(f.open("nope", f.eng), 404, "NotFound", "station_not_found", "unknown station");
    checkError(f.open("none", f.eng), 404, "NotFound", "", "no such camera");
    checkError(f.open("top", f.eng, R"({"input": 1})"), 400, "InvalidArgument", "", "bad input");
    checkError(f.open("top", f.eng, R"({"input": "side"})"), 404, "NotFound", "input_not_found",
               "unknown input");
    CHECK(!isOpen("modern"));

    Json j = parseBody(f.open("top", f.eng));
    CHECK(j["station"] == "top" && !j.contains("input") && j["idle_sec"] == 30);
    CHECK(j["exposure"] == Json::parse(R"({"feature": "ExposureTime", "value": 8000.0, "min": 20.0,
        "max": 60000000.0, "step": 10.0, "unit": "us", "auto_feature": "ExposureAuto",
        "auto": "Off"})"));
    CHECK(j["gain"] == Json::parse(R"({"feature": "Gain", "value": 2.0, "min": 0.0, "max": null,
        "step": 0.0, "unit": "dB", "auto_feature": "GainAuto", "auto": "Off"})"));
    const std::string id = j["id"].get<std::string>();
    CHECK(id.size() == 32);
    auto regs = regsOf("modern");
    CHECK(regs["TriggerMode.FrameStart"] == "On" && regs["TriggerSource.FrameStart"] == "Software");

    // 只写一个的只改一个；按步长取最近的。
    j = parseBody(f.set("top", id, {{"exposure", 1234.0}}));
    CHECK(j["id"] == id && isNear(j["exposure"]["value"], 1230) && isNear(j["gain"]["value"], 2));
    j = parseBody(f.set("top", id, {{"exposure", 500}, {"gain", 6.25}}));
    CHECK(isNear(j["exposure"]["value"], 500) && isNear(j["gain"]["value"], 6.25));
    for (const char* bad : {"", "[]", "{}", R"({"exposure": "5"})", R"({"exposure": null})"}) {
        checkError(f.cli->Put(Fixture::url("top", id), f.eng, bad, "application/json"), 400,
                   "InvalidArgument", "", bad);
    }
    // 有一个超出范围，两个都不改。
    checkError(f.set("top", id, {{"gain", 3}, {"exposure", 19}}), 400, "InvalidArgument", "",
               "too short");
    checkError(f.set("top", id, {{"exposure", 700}, {"gain", -1}}), 400, "InvalidArgument", "",
               "negative gain");
    // 第二个改不成，第一个也改回来。
    withDevice("modern", [](Device& d) { return d.refuse_gain = 1; });
    checkError(f.set("top", id, {{"exposure", 700}, {"gain", 3}}), 409, "FailedPrecondition", "",
               "locked gain");
    withDevice("modern", [](Device& d) { return d.refuse_gain = 0; });
    regs = regsOf("modern");
    CHECK(regs["ExposureTime"] == "500" && regs["Gain"] == "6.25");

    // 拍一张。
    ImageMessage shot = parseImageMessage(f.shoot("top", id));
    CHECK(shot.ok && shot.header["type"] == "image" && shot.header["station"] == "top");
    CHECK(!shot.header.contains("seq") && !shot.header.contains("frame_id"));
    CHECK(shot.header["width"] == 8 && shot.header["source_height"] == 4);
    CHECK(isNear(shot.header["tune"]["exposure"], 500) &&
          isNear(shot.header["tune"]["gain"], 6.25));
    CHECK(isNear(shot.header["tune"]["mean"], 0.4) &&
          isNear(shot.header["tune"]["saturated"], 0.25));
    CHECK(shot.pixels.size() == 32 && pixel(shot, 0, 0) == 255 && pixel(shot, 0, 1) == 51);
    checkError(f.shoot("top", id, "?max_side=1"), 400, "InvalidArgument", "", "max_side");
    CHECK(withDevice("modern", [](Device& d) { return d.shots; }) == 1);

    // 放开：曝光、增益、触发都是打开时的，选择器也是。
    CHECK(f.close("top", "0123") == 204 && isOpen("modern"));  // 别的编号，不碰
    CHECK(f.close("top", id) == 204 && !isOpen("modern"));
    auto want = kModern;
    want["ExposureTime"] = "8000";
    want["GainAuto"] = "Off";
    want["Gain"] = "2";
    CHECK(regsOf("modern") == want);
    CHECK(f.close("top", id) == 204);
    checkError(f.shoot("top", id), 404, "NotFound", "tune_gone", "shot after close");
    checkError(f.set("top", id, {{"gain", 1}}), 404, "NotFound", "tune_gone", "set after close");
}

// 相机不一样：老相机的名字、整数增益、没有范围；什么都没有；自动的先关掉，放开时开回去；几台相机。
void testCameras() {
    Fixture f;
    std::string id = f.opened("old");
    Json j = parseBody(f.set("old", id, {{"exposure", 4000.5}, {"gain", 6.6}}));
    CHECK(j["exposure"]["feature"] == "ExposureTimeAbs" && j["exposure"]["auto"].is_null());
    CHECK(j["exposure"]["min"].is_null() && j["exposure"]["max"].is_null());
    CHECK(j["exposure"]["auto_feature"].is_null() && isNear(j["exposure"]["value"], 4000.5));
    CHECK(j["gain"]["feature"] == "GainRaw" && regsOf("old")["GainRaw"] == "7");
    CHECK(regsOf("old")["TriggerMode"] == "On" && regsOf("old")["TriggerSource"] == "Software");
    CHECK(f.close("old", id) == 204);
    CHECK(regsOf("old") == (std::map<std::string, std::string>{{"ExposureTimeAbs", "3000"},
                                                               {"GainRaw", "4"},
                                                               {"TriggerMode", "Off"},
                                                               {"TriggerSource", "Line1"}}));

    j = parseBody(f.open("plain", f.eng));
    CHECK(j["exposure"].is_null() && j["gain"].is_null());
    id = j["id"].get<std::string>();
    checkError(f.set("plain", id, {{"gain", 1}}), 400, "InvalidArgument", "", "no gain");
    CHECK(parseImageMessage(f.shoot("plain", id)).header["tune"]["exposure"].is_null());
    f.server->stop();  // 服务退出时也放开
    CHECK(!isOpen("plain") && regsOf("plain")["TriggerMode"] == "Off");

    f.start("pair.json", std::chrono::seconds(30));
    j = parseBody(f.open("pair", f.eng, R"({"input": "side"})"));
    CHECK(j["input"] == "side" && isOpen("second") && !isOpen("modern"));
    CHECK(j["gain"]["auto"] == "Continuous");
    id = j["id"].get<std::string>();
    CHECK(parseImageMessage(f.shoot("pair", id)).header["input"] == "side");
    j = parseBody(f.set("pair", id, {{"gain", 9}}));
    CHECK(j["gain"]["auto"] == "Off" && isNear(j["gain"]["value"], 9));
    // 同一个人再打开主相机，这台先放开。
    j = parseBody(f.open("pair", f.eng));
    CHECK(j["input"] == "image" && isOpen("modern") && !isOpen("second"));
    CHECK(regsOf("second")["GainAuto"] == "Continuous");
    CHECK(f.close("pair", j["id"].get<std::string>()) == 204);
}

// 别人在调、开始运行、没人管了、相机断开。
void testReleased() {
    Fixture f;
    std::string id = f.opened("top");
    const auto busy = f.open("old", f.other);
    checkError(busy, 409, "FailedPrecondition", "busy", "somebody else");
    CHECK(busy->body.find("zhang") != std::string::npos && !isOpen("old"));

    // 正在曝光一分钟，开始运行不用等它。
    CHECK(f.set("top", id, {{"exposure", 60000000}})->status == 200);
    std::thread shooting([&] {
        httplib::Client cli("127.0.0.1", f.server->port());
        cli.set_read_timeout(std::chrono::seconds(20));
        checkError(cli.Post(Fixture::url("top", id) + "/shot", f.eng), 404, "NotFound", "tune_gone",
                   "interrupted shot");
    });
    CHECK(waitUntil([] { return withDevice("modern", [](Device& d) { return d.shots; }) == 1; }));
    const auto begin = Clock::now();
    CHECK(f.cli->Post("/api/v1/run/start", f.other)->status == 200);
    shooting.join();
    CHECK(Clock::now() - begin < std::chrono::seconds(10));
    CHECK(regsOf("modern")["ExposureTime"] == "8000");
    CHECK(regsOf("modern")["TriggerSource.FrameStart"] == "Line1");
    checkError(f.open("old", f.eng), 409, "FailedPrecondition", "running", "running");
    CHECK(f.cli->Post("/api/v1/run/stop", f.eng)->status == 200);

    // 拍不到图时还可以再拍；相机断开就没有了。
    id = f.opened("top");
    withDevice("modern", [](Device& d) { return d.no_image = true; });
    checkError(f.shoot("top", id), 504, "DeadlineExceeded", "no_image", "no image");
    withDevice("modern", [](Device& d) { return d.no_image = false; });
    CHECK(parseImageMessage(f.shoot("top", id)).ok);
    withDevice("modern", [](Device& d) { return d.lost = true; });
    checkError(f.shoot("top", id), 503, "Unavailable", "camera_lost", "lost");
    checkError(f.shoot("top", id), 404, "NotFound", "tune_gone", "after lost");
    CHECK(!isOpen("modern"));
    CHECK(f.open("old", f.other)->status == 200);  // 别人可以用了
}

void testIdle() {
    Fixture f(std::chrono::milliseconds(300));
    const std::string id = f.opened("old");
    CHECK(f.set("old", id, {{"gain", 9}})->status == 200);
    CHECK(waitUntil([] { return !isOpen("old"); }));
    CHECK(regsOf("old")["GainRaw"] == "4");
    checkError(f.shoot("old", id), 404, "NotFound", "tune_gone", "idle");
}

void testBrightness() {
    const auto check = [](const oi::Image& image, double mean, double saturated) {
        const Brightness b = measureBrightness(image);
        CHECK(std::fabs(b.mean - mean) < 1e-9 && std::fabs(b.saturated - saturated) < 1e-9);
    };
    check(oi::Image(), 0, 0);
    oi::Image gray = oi::Image::allocate(2, 2, 1, oi::PixelDepth::kU16);
    // 12 位相机的最亮 4095 左移后是 65520，10 位的 1023 是 65472。
    const std::uint16_t rows[2][2] = {{65520, 65472}, {65471, 0}};
    for (int y = 0; y < 2; ++y) {
        std::memcpy(gray.data.get() + gray.stride * static_cast<std::size_t>(y), rows[y], 4);
    }
    check(gray, (65520.0 + 65472 + 65471) / 65535 / 4, 0.5);
    // 彩色的有一个通道到顶就算，透明度不算。
    oi::Image color = oi::Image::allocate(2, 1, 4, oi::PixelDepth::kU8);
    const std::uint8_t bgra[8] = {255, 0, 0, 255, 51, 51, 51, 255};
    std::memcpy(color.data.get(), bgra, sizeof(bgra));
    check(color, 0.8 / 3, 0.5);
}

}  // namespace

int main() {
    CHECK(testRegistry().addCameraDriver(&makeTuneDriver).ok());
    RUN_TEST(testBrightness);
    RUN_TEST(testTune);
    RUN_TEST(testCameras);
    RUN_TEST(testReleased);
    RUN_TEST(testIdle);
    if (g_failures == 0) std::cout << "all camera tuning tests passed\n";
    return g_failures == 0 ? 0 : 1;
}
