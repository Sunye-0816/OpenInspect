// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli grab 的纯辅助逻辑（文件名生成、丢帧计数、软件触发配置）。
// 只依赖核心（oi::core），单独编成静态库供单元测试直接链接。
#pragma once

#include <cstdint>
#include <string>

#include "oi/camera.h"
#include "oi/status.h"

namespace oi {
namespace cli {

// 按帧号生成保存文件名：frame_id 非 0 时为 "frame_<frame_id>.png"；
// 相机不提供帧号（frame_id == 0）时按从 1 开始的取图序号命名为 "frame_seq<seq>.png"，
// 避免多帧互相覆盖。
std::string grabFrameFileName(std::uint64_t frame_id, std::uint64_t seq);

// 计算相邻两帧之间的丢帧数（兼容 GigE Vision 1.x 的 16 位帧号 65535 -> 1 回绕）。
// 任一帧号为 0 表示相机不提供帧号，不计丢帧。
std::uint64_t countDroppedFrames(std::uint64_t prev_id, std::uint64_t curr_id);

// 按 Aravis 0.8.36 arv_camera_set_trigger 的顺序配置软件触发：
// - 用户未用 --feature 指定 TriggerSelector 和 TriggerMode 时，先依次尝试关闭 AcquisitionStart、
//   FrameBurstStart、FrameStart，再按 FrameStart -> FrameBurstStart -> AcquisitionStart 的顺序
//   选中第一个受支持的触发选择器并设 TriggerMode=On（相机没有 TriggerSelector 返回 kNotFound
//   时退回直接设 TriggerMode=On）；
// - 用户指定了 TriggerSelector 但未指定 TriggerMode 时，直接设 TriggerMode=On；
// - 用户未指定 TriggerSource 时，设 TriggerSource=Software。
Status configureSoftwareTrigger(ICamera& camera, bool user_set_trigger_selector,
                                bool user_set_trigger_mode, bool user_set_trigger_source);

}  // namespace cli
}  // namespace oi
