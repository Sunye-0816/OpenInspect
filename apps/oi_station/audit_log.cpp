// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "audit_log.h"

#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <system_error>
#include <utility>

#include "time_text.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr char kFileName[] = "audit.jsonl";

}  // namespace

AuditLog::AuditLog(std::string data_dir, std::uintmax_t max_bytes, Clock clock)
    : data_dir_(std::move(data_dir)), max_bytes_(max_bytes), clock_(std::move(clock)) {
    if (!clock_) clock_ = [] { return std::chrono::system_clock::now(); };
}

std::string AuditLog::path() const { return (fs::u8path(data_dir_) / kFileName).u8string(); }

Status AuditLog::append(const AuditRecord& record) {
    const auto now = clock_();
    Json line;
    line["time"] = formatLocalTime(now);
    line["user"] = record.user ? Json(*record.user) : Json(nullptr);
    line["role"] = record.role ? Json(roleName(*record.role)) : Json(nullptr);
    line["client"] = record.client ? Json(*record.client) : Json(nullptr);
    line["action"] = record.action;
    line["target"] = record.target;
    line["result"] = record.result;
    if (!record.detail.is_null()) line["detail"] = record.detail;
    const std::string text = dumpJson(line) + "\n";

    std::lock_guard<std::mutex> lock(mutex_);
    const fs::path dir = fs::u8path(data_dir_);
    const fs::path file = dir / kFileName;
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::uintmax_t size = fs::file_size(file, ec);
    if (!ec && size > 0 && size + text.size() > max_bytes_) {
        const std::string stamp = formatFileStamp(now);
        fs::path rotated = dir / fs::u8path("audit-" + stamp + ".jsonl");
        for (int i = 1; fs::exists(rotated, ec) && i < 1000; ++i) {
            rotated = dir / fs::u8path("audit-" + stamp + "-" + std::to_string(i) + ".jsonl");
        }
        fs::rename(file, rotated, ec);
        if (ec) {
            return Status(StatusCode::kInternal,
                          "cannot rotate the audit log " + file.u8string() + ": " + ec.message());
        }
    }
    std::ofstream out(file, std::ios::binary | std::ios::app);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
    if (!out) {
        return Status(StatusCode::kInternal, "cannot write the audit log " + file.u8string());
    }
    return Status::Ok();
}

Status AuditLog::readRecent(std::size_t limit,
                            const std::optional<std::chrono::system_clock::time_point>& before,
                            std::vector<Json>* entries, bool* more) const {
    entries->clear();
    *more = false;
    std::string text;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const fs::path file = fs::u8path(data_dir_) / kFileName;
        std::error_code ec;
        if (!fs::exists(file, ec)) return Status::Ok();
        std::ifstream in(file, std::ios::binary);
        if (!in) {
            return Status(StatusCode::kInternal, "cannot read the audit log " + file.u8string());
        }
        std::ostringstream buf;
        buf << in.rdbuf();
        text = buf.str();
    }

    // 从文件末尾往前一行一行地看。
    std::size_t end = text.size();
    while (end > 0) {
        const std::size_t newline = text.rfind('\n', end - 1);
        const std::size_t start = newline == std::string::npos ? 0 : newline + 1;
        const std::size_t len = end - start;
        end = newline == std::string::npos ? 0 : newline;
        if (len == 0) continue;
        Json entry =
            Json::parse(text.begin() + static_cast<std::ptrdiff_t>(start),
                        text.begin() + static_cast<std::ptrdiff_t>(start + len), nullptr, false);
        if (entry.is_discarded() || !entry.is_object()) continue;
        if (before) {
            const auto time = entry.find("time");
            std::chrono::system_clock::time_point t;
            if (time == entry.end() || !time->is_string() ||
                !parseRfc3339(time->get<std::string>(), &t) || !(t < *before)) {
                continue;
            }
        }
        if (entries->size() == limit) {
            *more = true;
            break;
        }
        entries->push_back(std::move(entry));
    }
    return Status::Ok();
}

}  // namespace station
}  // namespace oi
