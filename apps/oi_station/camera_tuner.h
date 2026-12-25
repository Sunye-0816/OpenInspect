// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 调曝光（任务
// 042，docs/api/service-api.md 3.31）：停着的时候打开工位的一台相机，一边拍一边改曝光和
// 增益。只改相机里的值，不碰工位文件；放开时改回调之前的值。同一时间只调一台。
#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "api_json.h"
#include "oi/camera.h"
#include "oi/registry.h"
#include "oi/station.h"
#include "oi/status.h"
#include "oi/types.h"

namespace oi {
namespace station {

// 拍的一张。exposure、gain 是拍完时相机里的值，相机没有这一项时没有。
struct TuneShot {
    std::string station;
    std::string input;  // 几台相机的工位是哪台相机，一台的为空
    Image image;
    std::optional<double> exposure;
    std::optional<double> gain;
};

// 原图的平均亮度和过曝的像素占多少，都是 0~1（3.31 的 mean、saturated）。
struct Brightness {
    double mean = 0.0;
    double saturated = 0.0;
};
Brightness measureBrightness(const Image& image);

// 方法可以在不同线程里同时调用。
class CameraTuner {
public:
    // registry 和 plugin_mutex（创建驱动、打开相机时拿着）要比它活得久。
    CameraTuner(const Registry& registry, std::mutex& plugin_mutex, std::chrono::milliseconds idle);
    ~CameraTuner();

    CameraTuner(const CameraTuner&) = delete;
    CameraTuner& operator=(const CameraTuner&) = delete;

    // 打开工位 config 的第 index 台相机。owner 是登录的令牌：同一个令牌正在调的先放开，别人正在调时
    // 返回 kFailedPrecondition，*reason 为 "busy"。user 只用来告诉别人是谁在调。
    // 调用方要保证没在运行，而且这期间不会开始运行。成功时 *out 是 3.31 的返回。
    Status open(const StationConfig& config, std::size_t index, const std::string& owner,
                const std::string& user, Json* out, std::string* reason);

    // 改曝光、增益，没有值的不改。出错时改回这次以前的值。*reason 可能是 "tune_gone"。
    Status set(const std::string& id, std::optional<double> exposure, std::optional<double> gain,
               Json* out, std::string* reason);

    // 拍一张。*reason 可能是 "tune_gone"、"no_image"、"camera_lost"（这一次也没有了）。
    Status shoot(const std::string& id, TuneShot* out, std::string* reason);

    // 改回调之前的值，放开相机。正在拍的不等拍完。编号不对时什么都不做。
    void close(const std::string& id);
    // 不管是谁在调，都放开（开始运行）。
    void closeAny();
    // 放开，以后也不能再打开（服务退出）。
    void shutdown();
    // 太久没有请求的放开。正在做事的不算。
    void sweep();

private:
    using Clock = std::chrono::steady_clock;

    // 曝光或者增益：相机用的特性名和自动模式的特性名，相机没有这一项时 feature 为空。
    struct Item {
        const char* label = "";
        std::string feature;
        std::string auto_feature;
    };
    // 调之前的值。auto_mode 为空表示没有自动模式。
    struct SavedItem {
        std::string value;
        std::string auto_mode;
    };
    // 一个触发选择器调之前的设置，相机没有选择器时 selector 为空。
    struct SavedTrigger {
        std::string selector;
        std::string mode;
        std::string source;
    };
    struct Session;

    // 下面几个都拿着 camera_mutex_ 调用。
    // 按工位文件设好刚打开的相机，记下原值，设成软件触发，开始采集。
    Status prepare(const StationCamera& config);
    // 编号对应的相机还开着返回 Ok。
    Status find(const std::string& id, std::string* reason);
    Status sessionJson(Json* out);
    // 改回原值，放开。
    void release();
    // 不改回原值，直接放开。
    void drop();
    // st 是相机断开（kUnavailable）时放开它，*reason 写 "camera_lost"；别的错误原样返回。
    Status lost(const Status& st, std::string* reason);
    // 让正在拍的马上停下，等它放手，再在 camera_mutex_ 里做 action。
    template <typename Action>
    void interrupt(Action action);

    const Registry& registry_;
    std::mutex& plugin_mutex_;
    const std::chrono::milliseconds idle_;

    // 相机的一切都在这个锁里做，拍的时候也一直拿着。
    std::mutex camera_mutex_;
    std::unique_ptr<Session> session_;
    bool shut_down_ = false;
    std::atomic<int> interrupts_{0};  // 有几个在等着放开相机，不是 0 时不再等图

    // 只管下面这几项，不用等相机。先拿 camera_mutex_ 再拿它。
    std::mutex info_mutex_;
    std::string current_id_;  // 空表示没有在调
    std::string owner_;
    std::string user_;
    std::string station_;
};

}  // namespace station
}  // namespace oi
