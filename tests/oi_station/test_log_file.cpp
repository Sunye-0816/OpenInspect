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
#include <system_error>
#include <thread>
#include <vector>

#include "station_log.h"
#include "time_text.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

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

// 捕获 std::cerr 输出的简单 RAII 工具（只用于单线程测试）。
struct CerrCapture {
    std::ostringstream buf;
    std::streambuf* prev = nullptr;
    CerrCapture() : prev(std::cerr.rdbuf(buf.rdbuf())) {}
    ~CerrCapture() { std::cerr.rdbuf(prev); }
};

std::size_t countLines(const std::string& text) {
    std::size_t n = 0;
    for (char c : text) {
        if (c == '\n') ++n;
    }
    return n;
}

// 核心回归测试：只有当前日志文件改不了名、历史文件都能删能改时，不能删掉历史日志，
// 应继续往当前文件追加（不丢行）、同一次连续失败只在 stderr 报一行、至少隔 60 秒再重试；
// 放开并拨过 60 秒后恢复正常轮转且所有内容都在。
void testBlockedCurrentRenamePreservesHistoryAndBacksOff() {
    TempDir dir;
    const fs::path base = dir.path / "oi_station.log";
    auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1766000000));
    bool block_current = false;
    int current_rename_attempts = 0;

    LogFile log(base.u8string(), 120, 10, [&now] { return now; });
    log.setRenameForTest([&](const fs::path& src, const fs::path& dst) -> std::error_code {
        if (src == base) {
            ++current_rename_attempts;
            if (block_current) return std::make_error_code(std::errc::permission_denied);
        }
        std::error_code ec;
        fs::rename(src, dst, ec);
        return ec;
    });
    CHECK(log.open().ok());

    // 先正常写出几轮历史日志（.1、.2、.3），并让当前文件里也有内容。
    for (int i = 0; i < 10; ++i) {
        CHECK(log.write("init-" + std::to_string(i) + " payload-0123456789abcdef").ok());
    }
    const auto hist1_before = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 1)));
    const auto hist2_before = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 2)));
    const auto hist3_before = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 3)));
    CHECK(!hist1_before.empty());
    CHECK(!hist2_before.empty());
    CHECK(!hist3_before.empty());

    // 挡住当前文件改名；连续写 15 行（远超 120 字节上限）。
    block_current = true;
    current_rename_attempts = 0;
    std::string cerr_during_block;
    {
        CerrCapture cap;
        for (int i = 0; i < 15; ++i) {
            CHECK(log.write("blocked-" + std::to_string(i) + " payload-0123456789abcdef").ok());
        }
        // 59 秒内再写也不应重试。
        now += std::chrono::seconds(59);
        CHECK(log.write("blocked-59s payload-0123456789abcdef").ok());
        cerr_during_block = cap.buf.str();
    }

    CHECK(current_rename_attempts == 1);
    CHECK(countLines(cerr_during_block) == 1);
    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 1))) == hist1_before);
    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 2))) == hist2_before);
    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 3))) == hist3_before);

    // 期间写进去的每一行都在当前文件里（文件已超过上限 120 字节）。
    const auto current_during = readLines(base);
    std::size_t bytes_during = 0;
    for (const auto& line : current_during) bytes_during += line.size() + 1;
    CHECK(bytes_during > 120);
    for (int i = 0; i < 15; ++i) {
        const std::string needle = "blocked-" + std::to_string(i) + " ";
        bool found = false;
        for (const auto& line : current_during) {
            if (line.find(needle) != std::string::npos) found = true;
        }
        CHECK(found);
    }

    // 拨到 60 秒后仍被挡住：重试一次，但同一次连续失败不再重复往 stderr 报。
    now += std::chrono::seconds(1);
    {
        CerrCapture cap;
        CHECK(log.write("blocked-60s payload-0123456789abcdef").ok());
        CHECK(cap.buf.str().empty());
    }
    CHECK(current_rename_attempts == 2);
    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 1))) == hist1_before);
    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 2))) == hist2_before);
    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 3))) == hist3_before);

    // 放开锁、不到 60 秒仍不重试；拨满 60 秒后再写一行，轮转成功。
    block_current = false;
    now += std::chrono::seconds(59);
    CHECK(log.write("still-backoff payload-0123456789abcdef").ok());
    CHECK(current_rename_attempts == 2);

    now += std::chrono::seconds(1);
    CHECK(log.write("after-recover payload-0123456789abcdef").ok());
    log.close();

    CHECK(current_rename_attempts == 3);
    // 历史整体往后挪一位，刚轮转下来的大文件进 .1，新行在当前文件里。
    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 2))) == hist1_before);
    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 3))) == hist2_before);
    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 4))) == hist3_before);
    const auto rotated_one = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 1)));
    bool has_first_blocked = false;
    bool has_last_blocked = false;
    for (const auto& line : rotated_one) {
        if (line.find("blocked-0 ") != std::string::npos) has_first_blocked = true;
        if (line.find("still-backoff ") != std::string::npos) has_last_blocked = true;
    }
    CHECK(has_first_blocked);
    CHECK(has_last_blocked);
    const auto fresh_cur = readLines(base);
    CHECK(fresh_cur.size() == 1 && fresh_cur[0].find("after-recover ") != std::string::npos);
}

// 不靠测试钩子、用真实文件系统失败（临时位置放一个非空目录）验证全平台行为。
void testBlockedByNonEmptyStagingDir() {
    TempDir dir;
    const fs::path base = dir.path / "oi_station.log";
    auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1766001000));
    LogFile log(base.u8string(), 120, 10, [&now] { return now; });
    CHECK(log.open().ok());

    for (int i = 0; i < 8; ++i) {
        CHECK(log.write("pre-" + std::to_string(i) + " payload-0123456789abcdef").ok());
    }
    const auto hist1 = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 1)));
    const auto hist2 = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 2)));
    CHECK(!hist1.empty() && !hist2.empty());

    const fs::path staging = fs::u8path(LogFile::rotatingPath(base.u8string()));
    fs::create_directories(staging);
    {
        std::ofstream marker(staging / "keep", std::ios::binary);
        marker << "block rename";
    }

    {
        CerrCapture cap;
        for (int i = 0; i < 10; ++i) {
            CHECK(log.write("dirblock-" + std::to_string(i) + " payload-0123456789abcdef").ok());
        }
        CHECK(countLines(cap.buf.str()) == 1);
    }
    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 1))) == hist1);
    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 2))) == hist2);

    fs::remove_all(staging);
    now += std::chrono::seconds(60);
    CHECK(log.write("dirblock-done payload-0123456789abcdef").ok());
    log.close();

    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 2))) == hist1);
    CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 3))) == hist2);
    const auto cur = readLines(base);
    CHECK(cur.size() == 1 && cur[0].find("dirblock-done ") != std::string::npos);
}

// 上次轮转到一半进程退出留下的 .rotating 文件：下次轮转时当作最新一份历史放进 .1，不删。
void testLeftoverRotatingFilePreserved() {
    TempDir dir;
    const fs::path base = dir.path / "oi_station.log";
    const fs::path hist1_path = fs::u8path(LogFile::rotatedPath(base.u8string(), 1));
    const fs::path staging_path = fs::u8path(LogFile::rotatingPath(base.u8string()));
    {
        std::ofstream f(hist1_path, std::ios::binary);
        f << "2026-12-19 00:00:01.000 old-hist-1\n";
    }
    {
        std::ofstream f(staging_path, std::ios::binary);
        f << "2026-12-19 00:00:02.000 leftover-rotating\n";
    }

    LogFile log(base.u8string(), 100, 10);
    CHECK(log.open().ok());
    // 每行 60 字节（24 字节时间戳 + 35 字节正文 + 1 字节换行）；写第 2 行时 60 + 60 > 100
    // 触发一次轮转： 先收容 leftover -> .1（old-hist-1 -> .2），再把 cur-line-1 -> .1（leftover ->
    // .2，old-hist-1 -> .3）， 最后 cur-line-2 写入新打开的当前文件。
    CHECK(log.write("cur-line-1 payload-0123456789abcdef").ok());
    CHECK(log.write("cur-line-2 payload-0123456789abcdef").ok());
    log.close();

    CHECK(!fs::exists(staging_path));
    const auto cur = readLines(base);
    const auto r1 = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 1)));
    const auto r2 = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 2)));
    const auto r3 = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 3)));
    CHECK(cur.size() == 1 && cur[0].find("cur-line-2") != std::string::npos);
    CHECK(r1.size() == 1 && r1[0].find("cur-line-1") != std::string::npos);
    CHECK(r2.size() == 1 && r2[0].find("leftover-rotating") != std::string::npos);
    CHECK(r3.size() == 1 && r3[0].find("old-hist-1") != std::string::npos);
}

#if defined(_WIN32)
// Windows 真实文件锁复现：用不含 FILE_SHARE_DELETE 的句柄开着当前日志文件（模拟查看工具/杀毒），
// 确认历史文件 .1~.3 不被删掉，释放句柄并拨过 60 秒后正常轮转。
void testWindowsLockedCurrentLogPreservesHistory() {
    TempDir dir;
    const fs::path base = dir.path / "oi_station.log";
    auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1766002000));
    LogFile log(base.u8string(), 120, 10, [&now] { return now; });
    CHECK(log.open().ok());

    for (int i = 0; i < 10; ++i) {
        CHECK(log.write("win-init-" + std::to_string(i) + " payload-0123456789abcdef").ok());
    }
    const auto hist1 = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 1)));
    const auto hist2 = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 2)));
    const auto hist3 = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 3)));
    CHECK(!hist1.empty() && !hist2.empty() && !hist3.empty());

    HANDLE lock_handle =
        CreateFileW(base.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(lock_handle != INVALID_HANDLE_VALUE);
    if (lock_handle != INVALID_HANDLE_VALUE) {
        {
            CerrCapture cap;
            for (int i = 0; i < 15; ++i) {
                CHECK(log.write("win-locked-" + std::to_string(i) + " payload-0123456789abcdef")
                          .ok());
            }
            CHECK(countLines(cap.buf.str()) == 1);
        }
        CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 1))) == hist1);
        CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 2))) == hist2);
        CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 3))) == hist3);
        const auto cur_locked = readLines(base);
        std::size_t bytes_locked = 0;
        for (const auto& line : cur_locked) bytes_locked += line.size() + 1;
        CHECK(bytes_locked > 120);
        for (int i = 0; i < 15; ++i) {
            const std::string needle = "win-locked-" + std::to_string(i) + " ";
            bool found = false;
            for (const auto& line : cur_locked) {
                if (line.find(needle) != std::string::npos) found = true;
            }
            CHECK(found);
        }

        CloseHandle(lock_handle);
        now += std::chrono::seconds(59);
        CHECK(log.write("win-backoff payload-0123456789abcdef").ok());
        CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 1))) == hist1);

        now += std::chrono::seconds(1);
        CHECK(log.write("win-after payload-0123456789abcdef").ok());
        log.close();

        CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 2))) == hist1);
        CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 3))) == hist2);
        CHECK(readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 4))) == hist3);
        const auto rotated_one = readLines(fs::u8path(LogFile::rotatedPath(base.u8string(), 1)));
        bool has_locked_first = false;
        bool has_backoff = false;
        for (const auto& line : rotated_one) {
            if (line.find("win-locked-0 ") != std::string::npos) has_locked_first = true;
            if (line.find("win-backoff ") != std::string::npos) has_backoff = true;
        }
        CHECK(has_locked_first);
        CHECK(has_backoff);
        const auto cur = readLines(base);
        CHECK(cur.size() == 1 && cur[0].find("win-after ") != std::string::npos);
    }
}
#endif

// 历史槽位 .2 被占住（不可改名也不可删除）：轮转时不能删掉或覆盖 .1，多次重试后内容完好，
// 放开并拨过 60 秒后完整收容 .rotating 并轮转完。
void testBlockedMiddleHistoryPreservesSlotOne() {
    TempDir dir;
    const fs::path base = dir.path / "oi_station.log";
    const fs::path slot1 = fs::u8path(LogFile::rotatedPath(base.u8string(), 1));
    const fs::path slot2 = fs::u8path(LogFile::rotatedPath(base.u8string(), 2));
    const fs::path slot3 = fs::u8path(LogFile::rotatedPath(base.u8string(), 3));
    const fs::path slot4 = fs::u8path(LogFile::rotatedPath(base.u8string(), 4));
    const fs::path staging = fs::u8path(LogFile::rotatingPath(base.u8string()));

    const std::string hist1_line = "2026-12-19 00:00:01.000 hist-slot-1";
    const std::string hist2_line = "2026-12-19 00:00:02.000 hist-slot-2";
    {
        std::ofstream f(slot1, std::ios::binary);
        f << hist1_line << "\n";
    }
    // 用非空目录让 fs::remove(slot2) 也失败，配合改名钩子模拟 Windows 上被占住的 .2 文件。
    fs::create_directories(slot2);
    {
        std::ofstream f(slot2 / "locked", std::ios::binary);
        f << "busy";
    }

    auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1766003000));
    LogFile log(base.u8string(), 50, 10, [&now] { return now; });
    CHECK(log.open().ok());

    bool block_slot2 = true;
    log.setRenameForTest([&](const fs::path& src, const fs::path& dst) -> std::error_code {
        if (block_slot2 && (src == slot2 || dst == slot2)) {
            return std::make_error_code(std::errc::permission_denied);
        }
        std::error_code ec;
        fs::rename(src, dst, ec);
        return ec;
    });

    {
        CerrCapture cap;
        CHECK(log.write("mid-0 payload-0123456789abcdef").ok());
        // 触发第一次轮转（cur -> .rotating，但 .2 挪不动）。
        CHECK(log.write("mid-1 payload-0123456789abcdef").ok());
        // 拨过 61 秒再写两行触发重试。
        now += std::chrono::seconds(61);
        CHECK(log.write("mid-2 payload-0123456789abcdef").ok());
        now += std::chrono::seconds(61);
        CHECK(log.write("mid-3 payload-0123456789abcdef").ok());
        CHECK(countLines(cap.buf.str()) == 1);
    }

    // .1 内容必须还在，.rotating 留着 mid-0，当前文件里是 mid-1..mid-3。
    CHECK(readLines(slot1) == std::vector<std::string>{hist1_line});
    const auto staged = readLines(staging);
    CHECK(staged.size() == 1 && staged[0].find("mid-0 ") != std::string::npos);
    const auto cur_while_blocked = readLines(base);
    CHECK(cur_while_blocked.size() == 3);
    if (cur_while_blocked.size() == 3) {
        CHECK(cur_while_blocked[0].find("mid-1 ") != std::string::npos);
        CHECK(cur_while_blocked[1].find("mid-2 ") != std::string::npos);
        CHECK(cur_while_blocked[2].find("mid-3 ") != std::string::npos);
    }

    // 放开 .2（换回普通历史文件），拨过 60 秒再写一行，所有文件完整顺延。
    block_slot2 = false;
    fs::remove_all(slot2);
    {
        std::ofstream f(slot2, std::ios::binary);
        f << hist2_line << "\n";
    }
    now += std::chrono::seconds(60);
    CHECK(log.write("mid-4 payload-0123456789abcdef").ok());
    log.close();

    CHECK(!fs::exists(staging));
    const auto cur_after = readLines(base);
    CHECK(cur_after.size() == 1 && cur_after[0].find("mid-4 ") != std::string::npos);
    const auto r1 = readLines(slot1);
    CHECK(r1.size() == 3 && r1[0].find("mid-1 ") != std::string::npos &&
          r1[2].find("mid-3 ") != std::string::npos);
    const auto r2 = readLines(slot2);
    CHECK(r2.size() == 1 && r2[0].find("mid-0 ") != std::string::npos);
    CHECK(readLines(slot3) == std::vector<std::string>{hist1_line});
    CHECK(readLines(slot4) == std::vector<std::string>{hist2_line});
}

// .1~.9 全满且 .3 被占住：每 61 秒写一行连写 12 行，除首次腾空位删掉最老的 .9 外，
// 其余 7 份历史（.1/.2/.4~.8）一份不丢，且不丢写入行；放开并拨过 60 秒后能轮转完。
void testBlockedHistoryFullSlotsPreservesRemainingHistory() {
    TempDir dir;
    const fs::path base = dir.path / "oi_station.log";
    auto slot = [&](std::size_t i) { return fs::u8path(LogFile::rotatedPath(base.u8string(), i)); };
    const fs::path staging = fs::u8path(LogFile::rotatingPath(base.u8string()));

    std::vector<std::string> hist(10);
    for (std::size_t i = 1; i <= 9; ++i) {
        hist[i] = "2026-12-19 00:00:0" + std::to_string(i) + ".000 full-hist-" + std::to_string(i);
        if (i == 3) {
            fs::create_directories(slot(3));
            std::ofstream f(slot(3) / "locked", std::ios::binary);
            f << "busy";
        } else {
            std::ofstream f(slot(i), std::ios::binary);
            f << hist[i] << "\n";
        }
    }

    auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1766004000));
    LogFile log(base.u8string(), 50, 10, [&now] { return now; });
    CHECK(log.open().ok());

    bool block_slot3 = true;
    log.setRenameForTest([&](const fs::path& src, const fs::path& dst) -> std::error_code {
        if (block_slot3 && (src == slot(3) || dst == slot(3))) {
            return std::make_error_code(std::errc::permission_denied);
        }
        std::error_code ec;
        fs::rename(src, dst, ec);
        return ec;
    });

    {
        CerrCapture cap;
        for (int i = 0; i < 12; ++i) {
            if (i > 0) now += std::chrono::seconds(61);
            CHECK(log.write("full-" + std::to_string(i) + " payload-0123456789abcdef").ok());
        }
        CHECK(countLines(cap.buf.str()) == 1);
    }

    // 首次轮转时 .9 被删腾空位，.4~.8 挪到 .5~.9，.4 成空位后 .3 挪不动停下；
    // 后续 10 次重试都找到 .4 空位、不删 .9，7 份历史和 .rotating、cur 全在。
    CHECK(readLines(slot(1)) == std::vector<std::string>{hist[1]});
    CHECK(readLines(slot(2)) == std::vector<std::string>{hist[2]});
    CHECK(!fs::exists(slot(4)));
    CHECK(readLines(slot(5)) == std::vector<std::string>{hist[4]});
    CHECK(readLines(slot(6)) == std::vector<std::string>{hist[5]});
    CHECK(readLines(slot(7)) == std::vector<std::string>{hist[6]});
    CHECK(readLines(slot(8)) == std::vector<std::string>{hist[7]});
    CHECK(readLines(slot(9)) == std::vector<std::string>{hist[8]});
    const auto staged = readLines(staging);
    CHECK(staged.size() == 1 && staged[0].find("full-0 ") != std::string::npos);
    const auto cur_blocked = readLines(base);
    CHECK(cur_blocked.size() == 11);
    if (cur_blocked.size() == 11) {
        CHECK(cur_blocked.front().find("full-1 ") != std::string::npos);
        CHECK(cur_blocked.back().find("full-11 ") != std::string::npos);
    }

    // 放开 .3（恢复普通历史文件），拨过 60 秒写一行，完整轮转并保持顺序。
    block_slot3 = false;
    fs::remove_all(slot(3));
    {
        std::ofstream f(slot(3), std::ios::binary);
        f << hist[3] << "\n";
    }
    now += std::chrono::seconds(60);
    CHECK(log.write("full-after payload-0123456789abcdef").ok());
    log.close();

    CHECK(!fs::exists(staging));
    const auto cur_after = readLines(base);
    CHECK(cur_after.size() == 1 && cur_after[0].find("full-after ") != std::string::npos);
    const auto r1 = readLines(slot(1));
    CHECK(r1.size() == 11 && r1.front().find("full-1 ") != std::string::npos &&
          r1.back().find("full-11 ") != std::string::npos);
    const auto r2 = readLines(slot(2));
    CHECK(r2.size() == 1 && r2[0].find("full-0 ") != std::string::npos);
    CHECK(readLines(slot(3)) == std::vector<std::string>{hist[1]});
    CHECK(readLines(slot(4)) == std::vector<std::string>{hist[2]});
    CHECK(readLines(slot(5)) == std::vector<std::string>{hist[3]});
    CHECK(readLines(slot(6)) == std::vector<std::string>{hist[4]});
    CHECK(readLines(slot(7)) == std::vector<std::string>{hist[5]});
    CHECK(readLines(slot(8)) == std::vector<std::string>{hist[6]});
    CHECK(readLines(slot(9)) == std::vector<std::string>{hist[7]});
}

// 最老一份 .3（max_files=4 时槽位 1~3 全满）删不掉时：所有历史不动，放开并拨过 60 秒后恢复。
void testBlockedOldestHistoryPreservesAllHistory() {
    TempDir dir;
    const fs::path base = dir.path / "oi_station.log";
    auto slot = [&](std::size_t i) { return fs::u8path(LogFile::rotatedPath(base.u8string(), i)); };
    const fs::path staging = fs::u8path(LogFile::rotatingPath(base.u8string()));

    const std::string h1 = "2026-12-19 00:00:01.000 oldest-h1";
    const std::string h2 = "2026-12-19 00:00:02.000 oldest-h2";
    {
        std::ofstream(slot(1), std::ios::binary) << h1 << "\n";
        std::ofstream(slot(2), std::ios::binary) << h2 << "\n";
    }
    fs::create_directories(slot(3));
    std::ofstream(slot(3) / "locked", std::ios::binary) << "busy";

    auto now = std::chrono::system_clock::time_point(std::chrono::seconds(1766005000));
    LogFile log(base.u8string(), 50, 4, [&now] { return now; });
    CHECK(log.open().ok());

    {
        CerrCapture cap;
        CHECK(log.write("old-0 payload-0123456789abcdef").ok());
        CHECK(log.write("old-1 payload-0123456789abcdef").ok());
        now += std::chrono::seconds(61);
        CHECK(log.write("old-2 payload-0123456789abcdef").ok());
        CHECK(countLines(cap.buf.str()) == 1);
    }

    CHECK(readLines(slot(1)) == std::vector<std::string>{h1});
    CHECK(readLines(slot(2)) == std::vector<std::string>{h2});
    CHECK(fs::is_directory(slot(3)));
    const auto staged = readLines(staging);
    CHECK(staged.size() == 1 && staged[0].find("old-0 ") != std::string::npos);

    fs::remove_all(slot(3));
    std::ofstream(slot(3), std::ios::binary) << "2026-12-19 00:00:03.000 oldest-h3\n";
    now += std::chrono::seconds(60);
    CHECK(log.write("old-3 payload-0123456789abcdef").ok());
    log.close();

    CHECK(!fs::exists(staging));
    const auto cur = readLines(base);
    CHECK(cur.size() == 1 && cur[0].find("old-3 ") != std::string::npos);
    const auto r1 = readLines(slot(1));
    CHECK(r1.size() == 2 && r1[0].find("old-1 ") != std::string::npos &&
          r1[1].find("old-2 ") != std::string::npos);
    const auto r2 = readLines(slot(2));
    CHECK(r2.size() == 1 && r2[0].find("old-0 ") != std::string::npos);
    CHECK(readLines(slot(3)) == std::vector<std::string>{h1});
}

}  // namespace

int main() {
    testTimestampAndMultiline();
    testRotatedPathNames();
    testRotationAndMaxTenFiles();
    testMultithreadedWrites();
    testGlobalStationLog();
    testBlockedCurrentRenamePreservesHistoryAndBacksOff();
    testBlockedByNonEmptyStagingDir();
    testLeftoverRotatingFilePreserved();
    testBlockedMiddleHistoryPreservesSlotOne();
    testBlockedHistoryFullSlotsPreservesRemainingHistory();
    testBlockedOldestHistoryPreservesAllHistory();
#if defined(_WIN32)
    testWindowsLockedCurrentLogPreservesHistory();
#endif
    const int failures = g_failures.load();
    if (failures == 0) {
        std::cout << "all oi_station log file tests passed\n";
    } else {
        std::cerr << failures << " check(s) failed\n";
    }
    return failures;
}
