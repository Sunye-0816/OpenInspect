// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 调曝光（任务 042）接真的 acquire.aravis 插件。这个文件编成两个程序：
// - 网口相机：用 Aravis 自带的模拟器（127.0.0.1），特性是老的名字，图的亮度跟着曝光走；
// - USB3 相机：定义了 OI_FAKE_LIBUSB_PATH，下面接假的 libusb，所以不能链接 Aravis。
// 都是打开、改、拍，放开以后看相机里的参数和调之前是不是一样。
// 接口的各种返回见 test_camera_tune.cpp。退出码 = 失败的检查数。
#ifdef OI_FAKE_LIBUSB_PATH
#include "fake_libusb.h"
#include "oi/platform.h"
#else
#include <arv.h>
#endif

#include <chrono>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "camera_tuner.h"
#include "oi/plugin_loader.h"
#include "oi/registry.h"

namespace {

using namespace oi::station;

using Features = std::map<std::string, std::string>;

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

#define CHECK_OK(expr)                                                             \
    do {                                                                           \
        const oi::Status check_status = (expr);                                    \
        if (!check_status.ok()) {                                                  \
            ++g_failures;                                                          \
            std::cerr << __FILE__ << ":" << __LINE__                               \
                      << ": " #expr " failed: " << check_status.message() << "\n"; \
        }                                                                          \
    } while (0)

// 不经过服务，直接打开相机设参数，再读出调曝光会碰到的那些。
Features cameraAfter(const oi::Registry& registry, const std::string& id, const Features& changes) {
    Features now;
    std::unique_ptr<oi::ICameraDriver> driver;
    std::unique_ptr<oi::ICamera> camera;
    CHECK_OK(registry.createCameraDriver("acquire.aravis", &driver));
    if (!driver) return now;
    oi::CameraOpenSpec spec;
    spec.id = id;
    CHECK_OK(driver->open(spec, &camera));
    if (!camera) return now;
    for (const auto& [name, value] : changes) CHECK_OK(camera->setFeature(name, value));
    for (const char* name : {"ExposureTime", "ExposureTimeAbs", "ExposureAuto", "Gain", "GainRaw",
                             "GainAuto", "TriggerSelector", "TriggerMode", "TriggerSource"}) {
        std::string value;
        if (camera->getFeature(name, &value).ok()) now[name] = value;
    }
    return now;
}

struct Expected {
    std::string id;        // 相机
    Features before;       // 调之前设成这样，其中一项开着自动
    std::string exposure;  // 曝光、增益该用哪个特性
    std::string gain;
    std::string automatic;     // 开着自动的那一项的值，由相机定，不比
    bool shows_light = false;  // 图的亮度跟着曝光走
};

void checkTuning(const oi::Registry& registry, const Expected& expected) {
    Features before = cameraAfter(registry, expected.id, expected.before);
    CHECK(before.count(expected.exposure) == 1 && before.count(expected.gain) == 1);
    CHECK(before["TriggerMode"] == "Off");

    oi::StationConfig config;
    config.id = "top";
    config.cameras.resize(1);
    config.cameras[0].driver = "acquire.aravis";
    config.cameras[0].open.id = expected.id;
    config.cameras[0].features = {{"Width", "64"}, {"Height", "48"}, {"PixelFormat", "Mono8"}};

    std::mutex plugin_mutex;
    CameraTuner tuner(registry, plugin_mutex, std::chrono::seconds(30));
    Json tune;
    std::string reason;
    CHECK_OK(tuner.open(config, 0, "token", "max", &tune, &reason));
    if (!tune.is_object()) return;
    const std::string id = tune["id"].get<std::string>();
    CHECK(tune["exposure"]["feature"] == expected.exposure);
    CHECK(tune["gain"]["feature"] == expected.gain);
    // 滑块的两头用相机自己写的范围。
    CHECK(tune["exposure"]["min"].is_number() && tune["exposure"]["max"].is_number());
    CHECK(tune["gain"]["min"].is_number() && tune["gain"]["max"].is_number());

    double means[2] = {0.0, 0.0};
    const double exposures[2] = {1000.0, 10000.0};
    for (int i = 0; i < 2; ++i) {
        CHECK_OK(tuner.set(id, exposures[i], tune["gain"]["min"].get<double>(), &tune, &reason));
        CHECK(tune["exposure"]["value"] == exposures[i]);
        for (const char* key : {"exposure", "gain"}) {
            CHECK(tune[key]["auto"].is_null() || tune[key]["auto"] == "Off");
        }
        TuneShot shot;
        CHECK_OK(tuner.shoot(id, &shot, &reason));
        CHECK(shot.image.width == 64 && shot.image.height == 48);
        CHECK(shot.exposure && *shot.exposure == exposures[i]);
        CHECK(shot.gain && *shot.gain == tune["gain"]["value"].get<double>());
        means[i] = measureBrightness(shot.image).mean;
    }
    if (expected.shows_light) CHECK(means[1] > means[0] + 0.2);

    tuner.close(id);
    Features after = cameraAfter(registry, expected.id, {});
    before.erase(expected.automatic);
    after.erase(expected.automatic);
    CHECK(after == before);
    for (const auto& [name, value] : before) {
        if (after[name] != value) {
            std::cerr << "  " << name << ": '" << value << "' before, '" << after[name]
                      << "' after\n";
        }
    }
}

#ifdef OI_FAKE_LIBUSB_PATH
const FakeUsb* g_usb = nullptr;

bool loadFakeUsb() {
    void* library = nullptr;
    const oi::Status st = oi::loadLibrary(OI_FAKE_LIBUSB_PATH, &library);
    if (!st.ok()) {
        std::cerr << "Failed to load the fake libusb: " << st.message() << "\n";
        return false;
    }
    const auto entry = reinterpret_cast<FakeUsbEntry>(oi::findSymbol(library, "oi_fake_usb"));
    if (entry == nullptr) {
        std::cerr << "oi_fake_usb not found\n";
        return false;
    }
    g_usb = entry();
    return true;
}

void checkSimulated(const oi::Registry& registry) {
    g_usb->reset();
    CHECK(g_usb->plugCamera("Acme Vision", "U3-500M", "SN001") >= 0);
    Expected expected;
    expected.id = "Acme Vision-U3-500M-SN001";
    expected.before = {{"ExposureAuto", "Continuous"}, {"GainRaw", "100"}};
    expected.exposure = "ExposureTime";
    expected.gain = "Gain";
    expected.automatic = "ExposureTime";
    checkTuning(registry, expected);
}
#else
void checkSimulated(const oi::Registry& registry) {
    ArvGvFakeCamera* sim = arv_gv_fake_camera_new("127.0.0.1", "GV03");
    CHECK(sim != nullptr);
    if (sim == nullptr) return;
    CHECK(arv_gv_fake_camera_is_running(sim));
    Expected expected;
    expected.id = "127.0.0.1";
    expected.before = {{"ExposureTimeAbs", "4000"}, {"GainAuto", "Continuous"}};
    expected.exposure = "ExposureTimeAbs";
    expected.gain = "GainRaw";
    expected.automatic = "GainRaw";
    expected.shows_light = true;
    checkTuning(registry, expected);
    g_object_unref(sim);
}
#endif

}  // namespace

int main() {
#ifdef OI_FAKE_LIBUSB_PATH
    if (!loadFakeUsb()) return 1;  // 要在插件之前加载
#endif
    oi::Registry registry;
    oi::PluginLoader loader;
    const oi::Status st = loader.load(OI_ACQUIRE_ARAVIS_PLUGIN_PATH, registry);
    if (!st.ok()) {
        std::cerr << "Failed to load plugin: " << st.message() << "\n";
        return 1;
    }
    checkSimulated(registry);
    if (g_failures == 0) std::cout << "all tuning tests with simulated cameras passed\n";
    return g_failures;
}
