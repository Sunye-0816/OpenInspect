// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli grab 辅助函数（文件名生成、丢帧计数、软件触发配置）的单元测试（不依赖 OpenCV / Aravis）。
// 退出码 = 失败的检查数。
#include <cstdint>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "camera_grab_utils.h"
#include "oi/camera.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// 用于测试软件触发配置顺序的最小模拟相机。
class MockTriggerCamera final : public oi::ICamera {
public:
    bool has_trigger_selector = true;
    std::set<std::string> supported_selectors;
    std::string current_selector;
    std::map<std::string, std::string> trigger_mode_by_selector;
    std::string plain_trigger_mode;
    std::string trigger_source;
    std::vector<std::pair<std::string, std::string>> calls;

    oi::CameraDeviceInfo device() const override { return {}; }

    oi::Status setFeature(const std::string& name, const std::string& value) override {
        calls.emplace_back(name, value);
        if (name == "TriggerSelector") {
            if (!has_trigger_selector) {
                return {oi::StatusCode::kNotFound, "TriggerSelector not found"};
            }
            if (supported_selectors.count(value) == 0) {
                return {oi::StatusCode::kInvalidArgument, "unsupported selector " + value};
            }
            current_selector = value;
            return oi::Status::Ok();
        }
        if (name == "TriggerMode") {
            if (has_trigger_selector && !current_selector.empty()) {
                trigger_mode_by_selector[current_selector] = value;
            } else {
                plain_trigger_mode = value;
            }
            return oi::Status::Ok();
        }
        if (name == "TriggerSource") {
            trigger_source = value;
            return oi::Status::Ok();
        }
        return {oi::StatusCode::kNotFound, "unknown feature " + name};
    }

    oi::Status getFeature(const std::string& /*name*/, std::string* /*value*/) override {
        return {oi::StatusCode::kUnavailable, "not used"};
    }
    oi::Status executeCommand(const std::string& /*name*/) override { return oi::Status::Ok(); }
    oi::Status start() override { return oi::Status::Ok(); }
    oi::Status stop() override { return oi::Status::Ok(); }
    oi::Status grab(int /*timeout_ms*/, oi::Frame* /*out*/) override {
        return {oi::StatusCode::kUnavailable, "not used"};
    }
};

void testGrabFrameFileName() {
    // 非零帧号按帧号命名
    CHECK(oi::cli::grabFrameFileName(1, 1) == "frame_1.png");
    CHECK(oi::cli::grabFrameFileName(65535, 2) == "frame_65535.png");
    CHECK(oi::cli::grabFrameFileName(100000, 3) == "frame_100000.png");

    // 帧号为 0 时按取图序号（从 1 开始）命名，多帧不会互相覆盖
    CHECK(oi::cli::grabFrameFileName(0, 1) == "frame_seq1.png");
    CHECK(oi::cli::grabFrameFileName(0, 2) == "frame_seq2.png");
    CHECK(oi::cli::grabFrameFileName(0, 3) == "frame_seq3.png");
    CHECK(oi::cli::grabFrameFileName(0, 1) != oi::cli::grabFrameFileName(0, 2));
}

void testCountDroppedFrames() {
    // 任一帧号为 0（相机不提供帧号）不计丢帧
    CHECK(oi::cli::countDroppedFrames(0, 0) == 0);
    CHECK(oi::cli::countDroppedFrames(0, 5) == 0);
    CHECK(oi::cli::countDroppedFrames(5, 0) == 0);

    // 正常递增与丢帧
    CHECK(oi::cli::countDroppedFrames(1, 2) == 0);
    CHECK(oi::cli::countDroppedFrames(10, 11) == 0);
    CHECK(oi::cli::countDroppedFrames(10, 13) == 2);
    CHECK(oi::cli::countDroppedFrames(10, 10) == 0);

    // GigE Vision 1.x 的 16 位帧号回绕（65535 -> 1 连续，不丢帧；跳号按模 65535 算）
    CHECK(oi::cli::countDroppedFrames(65535, 1) == 0);
    CHECK(oi::cli::countDroppedFrames(65534, 1) == 1);
    CHECK(oi::cli::countDroppedFrames(65535, 2) == 1);
    CHECK(oi::cli::countDroppedFrames(65534, 2) == 2);
    CHECK(oi::cli::countDroppedFrames(65533, 3) == 4);

    // 64 位扩展帧号（> 65535）
    CHECK(oi::cli::countDroppedFrames(65535, 65536) == 0);
    CHECK(oi::cli::countDroppedFrames(70000, 70001) == 0);
    CHECK(oi::cli::countDroppedFrames(70000, 70005) == 4);
    CHECK(oi::cli::countDroppedFrames(70000, 1) == 0);
}

void testConfigureSoftwareTrigger() {
    // 1. 支持全部三个选择器，初始停在 FrameBurstStart 且 AcquisitionStart 开着：
    //    应全部先关掉，再选 FrameStart 开启并设 TriggerSource=Software。
    {
        MockTriggerCamera cam;
        cam.supported_selectors = {"AcquisitionStart", "FrameBurstStart", "FrameStart"};
        cam.current_selector = "FrameBurstStart";
        cam.trigger_mode_by_selector["AcquisitionStart"] = "On";
        cam.trigger_mode_by_selector["FrameBurstStart"] = "On";

        CHECK(oi::cli::configureSoftwareTrigger(cam, false, false, false).ok());
        CHECK(cam.current_selector == "FrameStart");
        CHECK(cam.trigger_mode_by_selector["AcquisitionStart"] == "Off");
        CHECK(cam.trigger_mode_by_selector["FrameBurstStart"] == "Off");
        CHECK(cam.trigger_mode_by_selector["FrameStart"] == "On");
        CHECK(cam.trigger_source == "Software");
    }

    // 2. 只有 FrameBurstStart 和 AcquisitionStart（无 FrameStart）：优先选 FrameBurstStart
    {
        MockTriggerCamera cam;
        cam.supported_selectors = {"AcquisitionStart", "FrameBurstStart"};
        cam.trigger_mode_by_selector["AcquisitionStart"] = "On";

        CHECK(oi::cli::configureSoftwareTrigger(cam, false, false, false).ok());
        CHECK(cam.current_selector == "FrameBurstStart");
        CHECK(cam.trigger_mode_by_selector["AcquisitionStart"] == "Off");
        CHECK(cam.trigger_mode_by_selector["FrameBurstStart"] == "On");
        CHECK(cam.trigger_source == "Software");
    }

    // 3. 相机根本没有 TriggerSelector（kNotFound）：直接设 TriggerMode=On 和 TriggerSource=Software
    {
        MockTriggerCamera cam;
        cam.has_trigger_selector = false;

        CHECK(oi::cli::configureSoftwareTrigger(cam, false, false, false).ok());
        CHECK(cam.plain_trigger_mode == "On");
        CHECK(cam.trigger_source == "Software");
    }

    // 4. 用户已经用 --feature 指定了 TriggerSelector：不改动选择器，只开 TriggerMode 与 Source
    {
        MockTriggerCamera cam;
        cam.supported_selectors = {"AcquisitionStart", "FrameBurstStart", "FrameStart"};
        cam.current_selector = "FrameBurstStart";

        CHECK(oi::cli::configureSoftwareTrigger(cam, true, false, false).ok());
        CHECK(cam.current_selector == "FrameBurstStart");
        CHECK(cam.trigger_mode_by_selector["FrameBurstStart"] == "On");
        CHECK(cam.trigger_source == "Software");
        for (const auto& c : cam.calls) {
            CHECK(c.first != "TriggerSelector");
        }
    }

    // 5. 用户指定了 TriggerMode 和 TriggerSource：两者和 TriggerSelector 都不再改动
    {
        MockTriggerCamera cam;
        cam.supported_selectors = {"AcquisitionStart", "FrameBurstStart", "FrameStart"};
        cam.current_selector = "FrameBurstStart";

        CHECK(oi::cli::configureSoftwareTrigger(cam, false, true, true).ok());
        CHECK(cam.calls.empty());
    }
}

}  // namespace

int main() {
    testGrabFrameFileName();
    testCountDroppedFrames();
    testConfigureSoftwareTrigger();
    if (g_failures == 0) {
        std::cout << "all oi_cli camera grab utils tests passed\n";
    }
    return g_failures;
}
