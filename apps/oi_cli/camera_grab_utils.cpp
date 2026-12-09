// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "camera_grab_utils.h"

#include <cstdint>
#include <string>

namespace oi {
namespace cli {

std::string grabFrameFileName(std::uint64_t frame_id, std::uint64_t seq) {
    if (frame_id == 0) {
        return "frame_seq" + std::to_string(seq) + ".png";
    }
    return "frame_" + std::to_string(frame_id) + ".png";
}

std::uint64_t countDroppedFrames(std::uint64_t prev_id, std::uint64_t curr_id) {
    if (prev_id == 0 || curr_id == 0) return 0;
    if (curr_id > prev_id) return curr_id - prev_id - 1;
    if (prev_id <= 65535 && curr_id < prev_id) {
        return (65535 - prev_id) + curr_id - 1;
    }
    return 0;
}

Status configureSoftwareTrigger(ICamera& camera, bool user_set_trigger_selector,
                                bool user_set_trigger_mode, bool user_set_trigger_source) {
    if (!user_set_trigger_mode) {
        bool selected_and_enabled = false;
        if (!user_set_trigger_selector) {
            bool has_selector = true;
            for (const char* sel : {"AcquisitionStart", "FrameBurstStart", "FrameStart"}) {
                Status st = camera.setFeature("TriggerSelector", sel);
                if (st.code() == StatusCode::kNotFound) {
                    has_selector = false;
                    break;
                }
                if (st.code() == StatusCode::kUnavailable || st.code() == StatusCode::kInternal) {
                    return {st.code(), std::string("setFeature(TriggerSelector=") + sel +
                                           "): " + st.message()};
                }
                if (st.ok()) {
                    st = camera.setFeature("TriggerMode", "Off");
                    if (!st.ok()) {
                        return {st.code(), "setFeature(TriggerMode=Off): " + st.message()};
                    }
                }
            }
            if (has_selector) {
                for (const char* sel : {"FrameStart", "FrameBurstStart", "AcquisitionStart"}) {
                    Status st = camera.setFeature("TriggerSelector", sel);
                    if (st.code() == StatusCode::kNotFound) {
                        break;
                    }
                    if (st.code() == StatusCode::kUnavailable ||
                        st.code() == StatusCode::kInternal) {
                        return {st.code(), std::string("setFeature(TriggerSelector=") + sel +
                                               "): " + st.message()};
                    }
                    if (st.ok()) {
                        st = camera.setFeature("TriggerMode", "On");
                        if (!st.ok()) {
                            return {st.code(), "setFeature(TriggerMode=On): " + st.message()};
                        }
                        selected_and_enabled = true;
                        break;
                    }
                }
            }
        }
        if (!selected_and_enabled) {
            Status st = camera.setFeature("TriggerMode", "On");
            if (!st.ok()) {
                return {st.code(), "setFeature(TriggerMode=On): " + st.message()};
            }
        }
    }

    if (!user_set_trigger_source) {
        Status st = camera.setFeature("TriggerSource", "Software");
        if (!st.ok()) {
            return {st.code(), "setFeature(TriggerSource=Software): " + st.message()};
        }
    }
    return Status::Ok();
}

}  // namespace cli
}  // namespace oi
