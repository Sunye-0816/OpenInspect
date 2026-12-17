// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 日志文件测试（任务 025，--log-file）：
// 1. 本地时间前缀（精确到毫秒 "YYYY-MM-DD HH:MM:SS.mmm"）与多行拆分。
// 2. UTF-8 中文目录与文件名自动建目录并写入。
// 3. 多线程并发写入不串行、不丢行、每行都有合法时间前缀。
// 4. 轮转命名（oi_station.log -> oi_station.1.log -> ...）与无扩展名文件轮转。
// 5. 超过上限自动轮转且最多保留 10 个文件，更早的删掉；校验各文件的新旧顺序。
// 6. 全局 openStationLogFile / logError / logInfo / closeStationLogFile。

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "station_log.h"
#include "time_text.h"

namespace {

namespace fs = std::filesystem;
using oi::station::LogFile;

std::atomic<int> g_failures{0};

#define CHECK(cond)                                                                          \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " << #cond << "\n"; \
            ++g_failures;                                                                    \
        }                                                                                    \
    } while (0)

struct TempDir {
    fs::path path;
    TempDir() {
        static std::atomic<int> counter{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const int seq = ++counter;
        path =
            fs::temp_directory_path() /
            fs::u8path("oi_station_日志测试_" + std::to_string(stamp) + "_" + std::to_string(seq));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::vector<std::string> readLines(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

void testTimestampAndMultiline() {
    TempDir dir;
    const fs::path file = dir.path / fs::u8path("中文子目录") / fs::u8path("检测日志.log");
    const auto fixed_time =
        std::chrono::system_clock::time_point(std::chrono::milliseconds(1765929600123LL));
    const std::string expected_stamp = oi::station::formatLogTime(fixed_time);
    const std::regex stamp_re(R"(^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}$)");
    CHECK(std::regex_match(expected_stamp, stamp_re));
    CHECK(expected_stamp.substr(expected_stamp.size() - 4) == ".123");

    LogFile log(file.u8string(), LogFile::kDefaultMaxBytes, LogFile::kDefaultMaxFiles,
                [fixed_time] { return fixed_time; });
    CHECK(log.open().ok());
    CHECK(log.write("first line").ok());
    CHECK(log.write("line a\nline b\n").ok());
    log.close();

    const auto lines = readLines(file);
    CHECK(lines.size() == 3);
    if (lines.size() == 3) {
        CHECK(lines[0] == expected_stamp + " first line");
        CHECK(lines[1] == expected_stamp + " line a");
        CHECK(lines[2] == expected_stamp + " line b");
    }
}

void testRotatedPathNames() {
    CHECK(LogFile::rotatedPath("/tmp/oi_station.log", 0) == "/tmp/oi_station.log");
    CHECK(LogFile::rotatedPath("/tmp/oi_station.log", 1) ==
          (fs::u8path("/tmp") / "oi_station.1.log").u8string());
    CHECK(LogFile::rotatedPath("/tmp/oi_station.log", 9) ==
          (fs::u8path("/tmp") / "oi_station.9.log").u8string());
    CHECK(LogFile::rotatedPath("/tmp/oi_station", 2) ==
          (fs::u8path("/tmp") / "oi_station.2").u8string());
    CHECK(LogFile::rotatedPath("/tmp/目录/服务.log", 3) ==
          (fs::u8path("/tmp/目录") / fs::u8path("服务.3.log")).u8string());
}

void testRotationAndMaxTenFiles() {
    TempDir dir;
    const fs::path base = dir.path / "oi_station.log";
    // 每行约 50 字节，上限 120 字节 -> 每写 2~3 行就轮转一次。写 40 行足以触发十余次轮转。
    LogFile log(base.u8string(), 120, 10);
    CHECK(log.open().ok());
    for (int i = 0; i < 40; ++i) {
        std::ostringstream oss;
        oss << "seq=" << i << " payload-0123456789abcdef";
        CHECK(log.write(oss.str()).ok());
    }
    log.close();

    // 最多留 10 个文件：oi_station.log 与 oi_station.1.log .. oi_station.9.log。
    std::size_t existing = 0;
    for (std::size_t i = 0; i < 10; ++i) {
        const fs::path p = fs::u8path(LogFile::rotatedPath(base.u8string(), i));
        CHECK(fs::exists(p));
        if (fs::exists(p)) ++existing;
    }
    CHECK(existing == 10);
    CHECK(!fs::exists(fs::u8path(LogFile::rotatedPath(base.u8string(), 10))));
    CHECK(!fs::exists(fs::u8path(LogFile::rotatedPath(base.u8string(), 11))));

    // 最新一行一定在 oi_station.log 里，最早的 seq=0 已被删掉。
    const auto newest = readLines(base);
    CHECK(!newest.empty() && newest.back().find("seq=39 ") != std::string::npos);
    bool found_oldest = false;
    for (std::size_t i = 0; i < 10; ++i) {
        for (const auto& line : readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), i)))) {
            if (line.find("seq=0 ") != std::string::npos) found_oldest = true;
        }
    }
    CHECK(!found_oldest);

    // 验证越老的文件序号越小（oi_station.log 的第一条 > .1.log 的最后一条 > ...）。
    auto firstSeq = [](const fs::path& p) -> int {
        const auto lines = readLines(p);
        if (lines.empty()) return -1;
        const std::size_t pos = lines.front().find("seq=");
        return pos == std::string::npos ? -1 : std::stoi(lines.front().substr(pos + 4));
    };
    int prev = firstSeq(base);
    CHECK(prev > 0);
    for (std::size_t i = 1; i < 10; ++i) {
        const int cur = firstSeq(fs::u8path(LogFile::rotatedPath(base.u8string(), i)));
        CHECK(cur >= 0 && cur < prev);
        prev = cur;
    }
}

void testMultithreadedWrites() {
    TempDir dir;
    const fs::path base = dir.path / "mt.log";
    LogFile log(base.u8string(), LogFile::kDefaultMaxBytes, LogFile::kDefaultMaxFiles);
    CHECK(log.open().ok());

    constexpr int kThreads = 8;
    constexpr int kPerThread = 100;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&log, t] {
            for (int i = 0; i < kPerThread; ++i) {
                CHECK(log.write("t" + std::to_string(t) + "-m" + std::to_string(i)).ok());
            }
        });
    }
    for (auto& th : threads) th.join();
    log.close();

    const auto lines = readLines(base);
    CHECK(lines.size() == kThreads * kPerThread);
    const std::regex line_re(R"(^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3} t(\d+)-m(\d+)$)");
    std::set<std::string> seen;
    for (const auto& line : lines) {
        std::smatch m;
        CHECK(std::regex_match(line, m, line_re));
        if (m.size() == 3) seen.insert(m[1].str() + ":" + m[2].str());
    }
    CHECK(seen.size() == kThreads * kPerThread);
}

void testGlobalStationLog() {
    TempDir dir;
    const fs::path file = dir.path / fs::u8path("全局日志.log");
    CHECK(!oi::station::stationLogToFile());
    CHECK(oi::station::openStationLogFile(file.u8string()).ok());
    CHECK(oi::station::stationLogToFile());
    oi::station::logInfo("started listening");
    oi::station::logError("warning: sample error");
    oi::station::closeStationLogFile();
    CHECK(!oi::station::stationLogToFile());

    const auto lines = readLines(file);
    CHECK(lines.size() == 2);
    const std::regex line_re(R"(^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3} .+)");
    if (lines.size() == 2) {
        CHECK(std::regex_match(lines[0], line_re) &&
              lines[0].find("started listening") != std::string::npos);
        CHECK(std::regex_match(lines[1], line_re) &&
              lines[1].find("warning: sample error") != std::string::npos);
    }
}

}  // namespace

int main() {
    testTimestampAndMultiline();
    testRotatedPathNames();
    testRotationAndMaxTenFiles();
    testMultithreadedWrites();
    testGlobalStationLog();
    const int failures = g_failures.load();
    if (failures == 0) {
        std::cout << "all oi_station log file tests passed\n";
    } else {
        std::cerr << failures << " check(s) failed\n";
    }
    return failures;
}
