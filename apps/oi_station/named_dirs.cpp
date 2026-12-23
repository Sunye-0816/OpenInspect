// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "named_dirs.h"

#include <thread>
#include <vector>

#include "entry_name.h"
#include "station_log.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

bool startsWith(const std::string& s, const std::string& prefix) {
    return s.compare(0, prefix.size(), prefix) == 0;
}

}  // namespace

// C++17 没有文件时钟和系统时钟的换算：两个时钟只差一个常数，量一次以后一直用它，同一个文件每次换算
// 出来的时间才一样。
std::chrono::system_clock::time_point toSystemTime(fs::file_time_type t) {
    static const auto offset = std::chrono::system_clock::now().time_since_epoch() -
                               std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                   fs::file_time_type::clock::now().time_since_epoch());
    return std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(t.time_since_epoch()) +
        offset);
}

bool nameTaken(const fs::path& root, const std::string& name) {
    // exists() 按文件系统自己的规则比大小写；循环补上区分大小写的文件系统。
    std::error_code ec;
    if (fs::exists(fs::symlink_status(root / fs::u8path(name), ec))) return true;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (foldEntryName(it->path().filename().u8string()) == foldEntryName(name)) return true;
    }
    return false;
}

bool findNamedDir(const fs::path& root, const std::string& name, fs::path* out) {
    if (startsWith(name, ".")) return false;
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().u8string() != name) continue;
        std::error_code entry_error;
        if (!it->is_directory(entry_error)) return false;
        *out = it->path();
        return true;
    }
    return false;
}

fs::path temporaryDir(const fs::path& root) {
    std::error_code ec;
    for (int n = 1;; ++n) {
        const fs::path path = root / fs::u8path(kTemporaryPrefix + std::to_string(n));
        if (!fs::exists(fs::symlink_status(path, ec))) return path;
    }
}

void renameWithRetry(const fs::path& from, const fs::path& to, std::error_code& ec) {
    for (int i = 0; i < 20; ++i) {
        fs::rename(from, to, ec);
        if (ec != std::errc::permission_denied) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

Status removeNamedDir(const fs::path& root, const std::string& name, bool* removed) {
    *removed = false;
    fs::path dir;
    if (!findNamedDir(root, name, &dir)) return Status::Ok();
    const fs::path trash = temporaryDir(root);
    std::error_code ec;
    renameWithRetry(dir, trash, ec);
    if (ec) {
        return Status(StatusCode::kFailedPrecondition,
                      "cannot delete '" + name + "', is it open? " + ec.message());
    }
    *removed = true;
    fs::remove_all(trash, ec);
    // 名字已经空出来了，剩下的下次启动时再删。
    if (ec) logError("[oi_station] cannot delete " + trash.u8string() + ": " + ec.message());
    return Status::Ok();
}

void removeTemporaryDirs(const fs::path& root) {
    std::vector<fs::path> leftovers;
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (startsWith(it->path().filename().u8string(), kTemporaryPrefix)) {
            leftovers.push_back(it->path());
        }
    }
    for (const auto& path : leftovers) {
        fs::remove_all(path, ec);
        if (ec) logError("[oi_station] cannot delete " + path.u8string() + ": " + ec.message());
    }
}

}  // namespace station
}  // namespace oi
