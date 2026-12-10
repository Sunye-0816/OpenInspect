// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "file_write.h"

#include <cstdio>
#include <filesystem>
#include <random>
#include <system_error>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

std::FILE* openForWrite(const fs::path& path) {
#if defined(_WIN32)
    std::FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0) return nullptr;
    return f;
#else
    return std::fopen(path.c_str(), "wb");
#endif
}

// 把文件内容从系统的缓存写到磁盘上。
bool syncToDisk(std::FILE* f) {
#if defined(_WIN32)
    return _commit(_fileno(f)) == 0;
#else
    return fsync(fileno(f)) == 0;
#endif
}

}  // namespace

Status writeFileDurably(const std::string& utf8_path, const std::string& bytes) {
    std::FILE* f = openForWrite(fs::u8path(utf8_path));
    if (f == nullptr) {
        return Status(StatusCode::kInternal, "cannot open " + utf8_path + " for writing");
    }
    bool ok = bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    ok = std::fflush(f) == 0 && ok;
    ok = ok && syncToDisk(f);
    ok = std::fclose(f) == 0 && ok;
    if (!ok) return Status(StatusCode::kInternal, "cannot write " + utf8_path);
    return Status::Ok();
}

Status replaceFileDurably(const std::string& utf8_path, const std::string& bytes) {
    const fs::path target = fs::u8path(utf8_path);
    std::random_device rd;
    fs::path tmp = target;
    tmp += fs::u8path(".tmp-" + std::to_string(rd()));
    Status st = writeFileDurably(tmp.u8string(), bytes);
    if (st.ok()) {
        std::error_code ec;
        fs::rename(tmp, target, ec);
        if (!ec) return Status::Ok();
        st = Status(StatusCode::kInternal, "cannot replace " + utf8_path + ": " + ec.message());
    }
    std::error_code ignored;
    fs::remove(tmp, ignored);
    return st;
}

}  // namespace station
}  // namespace oi
