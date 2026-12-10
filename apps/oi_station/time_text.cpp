// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "time_text.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>

namespace oi {
namespace station {
namespace {

// 公历日期到 1970-01-01 的天数（Howard Hinnant 的 days_from_civil）。
std::int64_t daysFromCivil(std::int64_t y, unsigned m, unsigned d) {
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

// 把分解后的时间当成 UTC 换算成秒，用来求本地时间和 UTC 的差。
std::int64_t civilSeconds(const std::tm& t) {
    return daysFromCivil(static_cast<std::int64_t>(t.tm_year) + 1900,
                         static_cast<unsigned>(t.tm_mon + 1), static_cast<unsigned>(t.tm_mday)) *
               86400 +
           t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
}

}  // namespace

std::string formatLocalTime(std::chrono::system_clock::time_point t) {
    const std::int64_t ms_total =
        std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
    std::int64_t secs = ms_total / 1000;
    std::int64_t ms = ms_total % 1000;
    if (ms < 0) {
        ms += 1000;
        secs -= 1;
    }
    const std::time_t tt = static_cast<std::time_t>(secs);
    std::tm local{};
    std::tm utc{};
#if defined(_WIN32)
    localtime_s(&local, &tt);
    gmtime_s(&utc, &tt);
#else
    localtime_r(&tt, &local);
    gmtime_r(&tt, &utc);
#endif
    const std::int64_t offset_min = (civilSeconds(local) - civilSeconds(utc)) / 60;
    const char sign = offset_min < 0 ? '-' : '+';
    const std::int64_t abs_min = offset_min < 0 ? -offset_min : offset_min;

    char buf[128];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03d%c%02d:%02d",
                  local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour,
                  local.tm_min, local.tm_sec, static_cast<int>(ms), sign,
                  static_cast<int>(abs_min / 60), static_cast<int>(abs_min % 60));
    return buf;
}

}  // namespace station
}  // namespace oi
