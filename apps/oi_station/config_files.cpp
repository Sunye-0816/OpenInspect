// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "config_files.h"

#include <monocypher.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>
#include <utility>

#include "file_write.h"
#include "time_text.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;
namespace mc = ::oi_monocypher;

}  // namespace

std::string contentRevision(const std::string& bytes) {
    std::uint8_t hash[8];
    mc::crypto_blake2b(hash, sizeof(hash), reinterpret_cast<const std::uint8_t*>(bytes.data()),
                       bytes.size());
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(sizeof(hash) * 2);
    for (const std::uint8_t b : hash) {
        out += kHex[b >> 4];
        out += kHex[b & 0x0F];
    }
    return out;
}

std::string displayPath(const std::string& utf8_path) {
    std::error_code ec;
    const fs::path path = fs::u8path(utf8_path);
    fs::path absolute = fs::absolute(path, ec);
    if (ec) absolute = path;
    fs::path canonical = fs::weakly_canonical(absolute, ec);
    if (ec) canonical = absolute.lexically_normal();
    return canonical.generic_u8string();
}

Status readConfigText(const std::string& utf8_path, ConfigText* out) {
    const fs::path path = fs::u8path(utf8_path);
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        return Status(StatusCode::kNotFound, "file not found: " + utf8_path);
    }
    const std::uintmax_t size = fs::file_size(path, ec);
    if (ec) return Status(StatusCode::kInternal, "cannot read " + utf8_path + ": " + ec.message());
    if (size > kMaxConfigFileBytes) {
        return Status(StatusCode::kInvalidArgument, utf8_path + " is larger than 8 MiB");
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) return Status(StatusCode::kInternal, "cannot open " + utf8_path);
    std::ostringstream text;
    text << in.rdbuf();
    if (in.bad()) return Status(StatusCode::kInternal, "cannot read " + utf8_path);
    ConfigText file;
    file.bytes = text.str();
    // 量过大小以后文件又被写长了。
    if (file.bytes.size() > kMaxConfigFileBytes) {
        return Status(StatusCode::kInvalidArgument, utf8_path + " is larger than 8 MiB");
    }
    file.path = displayPath(utf8_path);
    file.revision = contentRevision(file.bytes);
    *out = std::move(file);
    return Status::Ok();
}

Json configFileJson(const ConfigText& file) {
    Json j;
    j["path"] = file.path;
    j["revision"] = file.revision;
    Json content = Json::parse(file.bytes, nullptr, false);
    if (content.is_discarded()) {
        j["content"] = nullptr;
        j["text"] = file.bytes;  // 输出时 dumpJson 把不合法的 UTF-8 换成 U+FFFD
    } else {
        j["content"] = std::move(content);
        j["text"] = nullptr;
    }
    return j;
}

std::string configFileText(const Json& content) {
    return content.dump(2, ' ', false, Json::error_handler_t::replace) + "\n";
}

Status writeBackup(const std::string& data_dir, const std::string& name, const std::string& bytes,
                   std::chrono::system_clock::time_point t, std::string* relative,
                   FileAccess access, const std::string& extension) {
    const fs::path dir = fs::u8path(data_dir) / "backups";
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        return Status(StatusCode::kInternal,
                      "cannot create the backup directory " + dir.u8string() + ": " + ec.message());
    }
    int ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count() % 1000);
    if (ms < 0) ms += 1000;
    char ms_text[16];
    std::snprintf(ms_text, sizeof(ms_text), "%03d", ms);
    const std::string stem = formatFileStamp(t) + "_" + ms_text + "_" + name;
    for (int n = 1; n <= 1000; ++n) {
        const std::string file_name = stem + (n == 1 ? "" : "_" + std::to_string(n)) + extension;
        const fs::path path = dir / fs::u8path(file_name);
        if (fs::exists(path, ec) || ec) continue;
        Status st =
            access == FileAccess::kPrivate ? createPrivateFile(path.u8string()) : Status::Ok();
        if (st.ok()) st = writeFileDurably(path.u8string(), bytes);
        if (!st.ok()) return st;
        *relative = "backups/" + file_name;
        return Status::Ok();
    }
    return Status(StatusCode::kInternal, "cannot find a free backup name for " + stem);
}

bool findStationFlow(const StationFile& file, const std::string& station, FlowRef* out) {
    const StationConfig* self = nullptr;
    for (const auto& s : file.stations) {
        if (s.id == station) {
            self = &s;
            break;
        }
    }
    if (self == nullptr) return false;
    FlowRef ref;
    ref.path = displayPath(self->flow_path);
    for (const auto& s : file.stations) {
        if (&s == self || displayPath(s.flow_path) == ref.path) ref.stations.push_back(s.id);
    }
    *out = std::move(ref);
    return true;
}

}  // namespace station
}  // namespace oi
