// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "station_log.h"

#include <filesystem>
#include <ios>
#include <iostream>
#include <memory>
#include <system_error>
#include <utility>

#include "time_text.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

// 去掉末尾单个 \r?\n，按 \n 逐行加上时间戳前缀，保证每行都以 "YYYY-MM-DD HH:MM:SS.mmm" 开头。
std::string formatLines(const std::string& stamp, const std::string& message) {
    std::size_t end = message.size();
    if (end > 0 && message[end - 1] == '\n') --end;
    if (end > 0 && message[end - 1] == '\r') --end;
    if (end == 0) return stamp + "\n";

    std::string out;
    out.reserve(end + stamp.size() + 4);
    std::size_t pos = 0;
    while (pos <= end) {
        const std::size_t nl = message.find('\n', pos);
        const std::size_t line_end = (nl == std::string::npos || nl > end) ? end : nl;
        std::size_t clean_end = line_end;
        if (clean_end > pos && message[clean_end - 1] == '\r') --clean_end;
        out.append(stamp);
        if (clean_end > pos) {
            out.push_back(' ');
            out.append(message, pos, clean_end - pos);
        }
        out.push_back('\n');
        if (nl == std::string::npos || nl >= end) break;
        pos = nl + 1;
    }
    return out;
}

std::mutex& globalLogMutex() {
    static std::mutex mutex;
    return mutex;
}

std::shared_ptr<LogFile>& globalLogFile() {
    static std::shared_ptr<LogFile> file;
    return file;
}

std::shared_ptr<LogFile> currentLogFile() {
    std::lock_guard<std::mutex> lock(globalLogMutex());
    return globalLogFile();
}

}  // namespace

LogFile::LogFile(std::string utf8_path, std::uintmax_t max_bytes, std::size_t max_files,
                 Clock clock)
    : path_(std::move(utf8_path)),
      max_bytes_(max_bytes > 0 ? max_bytes : 1),
      max_files_(max_files > 0 ? max_files : 1),
      clock_(std::move(clock)) {
    if (!clock_) clock_ = [] { return std::chrono::system_clock::now(); };
}

std::string LogFile::rotatedPath(const std::string& utf8_base_path, std::size_t index) {
    if (index == 0) return utf8_base_path;
    const fs::path base = fs::u8path(utf8_base_path);
    const std::string name =
        base.stem().u8string() + "." + std::to_string(index) + base.extension().u8string();
    return (base.parent_path() / fs::u8path(name)).u8string();
}

Status LogFile::openStreamLocked() {
    const fs::path file = fs::u8path(path_);
    const fs::path parent = file.parent_path();
    std::error_code ec;
    if (!parent.empty()) {
        fs::create_directories(parent, ec);
        if (ec) {
            return Status(StatusCode::kInternal,
                          "cannot create log directory " + parent.u8string() + ": " + ec.message());
        }
    }
    out_.close();
    out_.clear();
    out_.open(file, std::ios::binary | std::ios::app);
    if (!out_) {
        return Status(StatusCode::kInternal, "cannot open log file " + file.u8string());
    }
    ec.clear();
    const std::uintmax_t sz = fs::file_size(file, ec);
    current_size_ = ec ? 0 : sz;
    return Status::Ok();
}

void LogFile::rotateLocked() {
    out_.close();
    std::error_code ec;
    if (max_files_ <= 1) {
        fs::remove(fs::u8path(path_), ec);
        current_size_ = 0;
        return;
    }
    // 先删最老的一份，再从大到小依次改名：.(n-2) -> .(n-1), ..., .1 -> .2, base -> .1。
    fs::remove(fs::u8path(rotatedPath(path_, max_files_ - 1)), ec);
    for (std::size_t i = max_files_ - 1; i >= 1; --i) {
        const fs::path src = fs::u8path(rotatedPath(path_, i - 1));
        const fs::path dst = fs::u8path(rotatedPath(path_, i));
        ec.clear();
        if (!fs::exists(src, ec) || ec) continue;
        fs::remove(dst, ec);
        ec.clear();
        fs::rename(src, dst, ec);
    }
    current_size_ = 0;
}

Status LogFile::open() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (path_.empty()) {
        return Status(StatusCode::kInvalidArgument, "log file path must not be empty");
    }
    return openStreamLocked();
}

Status LogFile::write(const std::string& message) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string text = formatLines(formatLogTime(clock_()), message);
    if (!out_.is_open()) {
        const Status st = openStreamLocked();
        if (!st.ok()) return st;
    }
    if (current_size_ > 0 && current_size_ + text.size() > max_bytes_) {
        rotateLocked();
        const Status st = openStreamLocked();
        if (!st.ok()) return st;
    }
    out_.write(text.data(), static_cast<std::streamsize>(text.size()));
    out_.flush();
    if (!out_) {
        return Status(StatusCode::kInternal, "cannot write log file " + path_);
    }
    current_size_ += text.size();
    return Status::Ok();
}

void LogFile::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    out_.close();
}

Status openStationLogFile(const std::string& utf8_path, std::uintmax_t max_bytes,
                          std::size_t max_files) {
    auto file = std::make_shared<LogFile>(utf8_path, max_bytes, max_files);
    const Status st = file->open();
    if (!st.ok()) return st;
    std::lock_guard<std::mutex> lock(globalLogMutex());
    globalLogFile() = std::move(file);
    return Status::Ok();
}

void closeStationLogFile() {
    std::shared_ptr<LogFile> prev;
    {
        std::lock_guard<std::mutex> lock(globalLogMutex());
        prev = std::move(globalLogFile());
    }
    if (prev) prev->close();
}

bool stationLogToFile() { return currentLogFile() != nullptr; }

void logError(const std::string& message) {
    if (auto file = currentLogFile()) {
        (void)file->write(message);
        return;
    }
    std::lock_guard<std::mutex> lock(globalLogMutex());
    std::cerr << message << "\n" << std::flush;
}

void logInfo(const std::string& message) {
    if (auto file = currentLogFile()) {
        (void)file->write(message);
        return;
    }
    std::lock_guard<std::mutex> lock(globalLogMutex());
    std::cout << message << "\n" << std::flush;
}

}  // namespace station
}  // namespace oi
