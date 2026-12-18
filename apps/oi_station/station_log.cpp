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

std::string LogFile::rotatingPath(const std::string& utf8_base_path) {
    return utf8_base_path + ".rotating";
}

void LogFile::setRenameForTest(RenameFn fn) {
    std::lock_guard<std::mutex> lock(mutex_);
    rename_fn_ = std::move(fn);
}

std::error_code LogFile::renamePathLocked(const fs::path& src, const fs::path& dst) const {
    if (rename_fn_) return rename_fn_(src, dst);
    std::error_code ec;
    fs::rename(src, dst, ec);
    return ec;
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
    // 用 tellp() 取真实流长度，避免 Windows NTFS 句柄未全关闭时 file_size() 读到旧目录缓存。
    out_.seekp(0, std::ios::end);
    const std::streampos pos = out_.tellp();
    if (pos >= 0) {
        current_size_ = static_cast<std::uintmax_t>(pos);
    } else {
        out_.clear();
        ec.clear();
        const std::uintmax_t sz = fs::file_size(file, ec);
        current_size_ = ec ? 0 : sz;
    }
    return Status::Ok();
}

void LogFile::recordRotateFailureLocked(std::chrono::system_clock::time_point now,
                                        const std::string& what, const std::error_code& ec) {
    has_rotate_failure_ = true;
    last_rotate_failure_ = now;
    if (!rotate_failing_) {
        rotate_failing_ = true;
        std::cerr << "warning: log rotation failed (" << what << ": " << ec.message()
                  << "); continuing to append to " << path_ << "\n"
                  << std::flush;
    }
}

void LogFile::clearRotateFailureLocked() {
    rotate_failing_ = false;
    has_rotate_failure_ = false;
}

bool LogFile::shiftHistoryIntoSlotOneLocked(const fs::path& staging, std::error_code* out_ec) {
    auto fail = [&](std::error_code e) {
        if (out_ec != nullptr) *out_ec = e ? e : std::make_error_code(std::errc::file_exists);
        return false;
    };
    auto slot = [&](std::size_t i) { return fs::u8path(rotatedPath(path_, i)); };
    std::error_code ec;
    // 从 .1 起找第一个空位；只有 .1 到 .(n-1) 全满时才删最老的一份腾位置，删不掉就停。
    std::size_t gap = 1;
    while (gap < max_files_) {
        ec.clear();
        const bool present = fs::exists(slot(gap), ec);
        if (ec) return fail(ec);
        if (!present) break;
        ++gap;
    }
    if (gap == max_files_) {
        gap = max_files_ - 1;
        ec.clear();
        fs::remove(slot(gap), ec);
        std::error_code check_ec;
        if (fs::exists(slot(gap), check_ec) || check_ec) return fail(ec ? ec : check_ec);
    }
    // 目标一定是空位：.(gap-1) -> .gap, ..., .1 -> .2，挪不动就停，不删也不覆盖别的文件。
    for (std::size_t i = gap; i >= 2; --i) {
        if (const auto e = renamePathLocked(slot(i - 1), slot(i))) return fail(e);
    }
    if (const auto e = renamePathLocked(staging, slot(1))) return fail(e);
    return true;
}

bool LogFile::rotateLocked(std::chrono::system_clock::time_point now) {
    out_.close();
    const fs::path current = fs::u8path(path_);
    std::error_code ec;
    if (max_files_ <= 1) {
        fs::remove(current, ec);
        if (ec) {
            recordRotateFailureLocked(now, "cannot remove " + path_, ec);
            return false;
        }
        clearRotateFailureLocked();
        current_size_ = 0;
        return true;
    }

    const fs::path staging = fs::u8path(rotatingPath(path_));
    // 上次轮转到一半退出留下的临时常规文件：先收容进 .1，不删掉。
    if (fs::is_regular_file(staging, ec) && !ec) {
        std::error_code recover_ec;
        if (!shiftHistoryIntoSlotOneLocked(staging, &recover_ec)) {
            recordRotateFailureLocked(now, "cannot move leftover " + staging.u8string(),
                                      recover_ec);
            return false;
        }
    }

    // 先把当前文件改名到临时位置；失败时完全不动任何历史日志。
    const std::error_code stage_ec = renamePathLocked(current, staging);
    if (stage_ec) {
        recordRotateFailureLocked(now, "cannot rename " + path_ + " to " + staging.u8string(),
                                  stage_ec);
        return false;
    }

    std::error_code shift_ec;
    if (!shiftHistoryIntoSlotOneLocked(staging, &shift_ec)) {
        // 当前文件已挪走，临时文件保留在磁盘上等下次收容；当前路径重新打开写新日志。
        current_size_ = 0;
        recordRotateFailureLocked(now, "cannot finalize " + staging.u8string(), shift_ec);
        return false;
    }

    clearRotateFailureLocked();
    current_size_ = 0;
    return true;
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
    const auto now = clock_();
    const std::string text = formatLines(formatLogTime(now), message);
    if (!out_.is_open()) {
        const Status st = openStreamLocked();
        if (!st.ok()) return st;
    }
    if (current_size_ > 0 && current_size_ + text.size() > max_bytes_) {
        const bool in_backoff = has_rotate_failure_ && now >= last_rotate_failure_ &&
                                (now - last_rotate_failure_) < kRotateRetryInterval;
        if (!in_backoff) {
            (void)rotateLocked(now);
            if (!out_.is_open()) {
                const Status st = openStreamLocked();
                if (!st.ok()) return st;
            }
        }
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
