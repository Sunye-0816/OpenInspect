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

FileWriter::~FileWriter() { close(); }

void FileWriter::close() {
    if (file_ != nullptr) std::fclose(file_);
    file_ = nullptr;
}

Status FileWriter::open(const std::string& utf8_path) {
    if (file_ != nullptr) return Status(StatusCode::kInternal, "a file is already open");
    path_ = utf8_path;
    file_ = openForWrite(fs::u8path(utf8_path));
    if (file_ == nullptr) {
        return Status(StatusCode::kInternal, "cannot open " + utf8_path + " for writing");
    }
    return Status::Ok();
}

Status FileWriter::write(const char* data, std::size_t size) {
    if (file_ != nullptr && (size == 0 || std::fwrite(data, 1, size, file_) == size)) {
        return Status::Ok();
    }
    return Status(StatusCode::kInternal, "cannot write " + path_);
}

Status FileWriter::finish(bool sync) {
    if (file_ == nullptr) return Status(StatusCode::kInternal, "no file is open");
    std::FILE* f = file_;
    file_ = nullptr;
    bool ok = std::fflush(f) == 0 && (!sync || syncToDisk(f));
    ok = std::fclose(f) == 0 && ok;
    if (!ok) return Status(StatusCode::kInternal, "cannot write " + path_);
    return Status::Ok();
}

Status writeFileDurably(const std::string& utf8_path, const std::string& bytes) {
    FileWriter file;
    Status st = file.open(utf8_path);
    if (st.ok()) st = file.write(bytes.data(), bytes.size());
    if (st.ok()) st = file.finish();
    return st;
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
