// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 下一件的工件编号（docs/api/service-api.md 3.15）：外面（HTTP、OPC
// UA）在拍照前写进来，工位收到帧时 取走，每个编号只用一次。
// 按时间对应：一帧用的是它到达之前最后写进来的编号，更早写的作废。检测比拍照慢、几帧排着队时，后面
// 几件的编号可能已经写进来了，不能让排队的帧拿走；丢了一帧时，它的编号也不会配给下一帧。
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>

namespace oi {
namespace station {

// 所有方法都可以从多个线程同时调用。时间都是 std::chrono::steady_clock 的读数（纳秒），和
// Image::timestamp_ns 一样。
class PartIds {
public:
    static constexpr std::size_t kMaxBytes = 128;
    // 每个工位最多留着几个还没用上的，超过时丢最早写的。
    static constexpr std::size_t kMaxPending = 64;

    // 1~128 字节的合法 UTF-8，没有控制字符。空字符串（表示清掉）不算合法编号，调用方先判断。
    static bool isValid(const std::string& part_id);

    // 从图上读到的文字（流程的 part_id_from）里取编号：第一个不是空的行，去掉两头的空白。没有这样的
    // 行，或者它不是合法编号时返回空字符串，不往后面的行找。
    static std::string fromText(const std::string& text);

    // 写一个编号；part_id 为空表示清掉：之后到的帧没有编号。
    void set(const std::string& station, const std::string& part_id, std::int64_t time_ns);
    void set(const std::string& station, const std::string& part_id);  // 时间是现在

    // 取走 frame_time_ns 到达的那一帧的编号，没有时返回空字符串。frame_time_ns 不大于 0（相机不给
    // 时间）时按现在算。
    std::string take(const std::string& station, std::int64_t frame_time_ns);

    // 最后写进来、还没用掉的编号；没有时为空字符串。
    std::string next(const std::string& station) const;

    // 清空所有工位。
    void clear();

private:
    struct Entry {
        std::int64_t time_ns = 0;
        std::string part_id;  // 空表示从这时起清掉了
    };
    mutable std::mutex mutex_;
    std::map<std::string, std::deque<Entry>> pending_;  // 先写的在前
};

}  // namespace station
}  // namespace oi
