// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "file_write.h"

#include <cstdio>
#include <filesystem>
#include <random>
#include <system_error>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
// sddl.h 要在 windows.h 后面。
#include <sddl.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "named_dirs.h"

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

Status createPrivateFile(const std::string& utf8_path) {
    const fs::path path = fs::u8path(utf8_path);
#if defined(_WIN32)
    // 不继承目录的权限（P）；SY 是系统，BA 是管理员组，OW 是文件的所有者。FA 是全部权限。
    constexpr const wchar_t* kPrivate = L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;OW)";
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    bool ok = ConvertStringSecurityDescriptorToSecurityDescriptorW(kPrivate, SDDL_REVISION_1,
                                                                   &descriptor, nullptr) != 0;
    if (ok) {
        SECURITY_ATTRIBUTES attributes{};
        attributes.nLength = sizeof(attributes);
        attributes.lpSecurityDescriptor = descriptor;
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, &attributes, CREATE_NEW,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        ok = file != INVALID_HANDLE_VALUE;
        if (ok) CloseHandle(file);
        LocalFree(descriptor);
    }
#else
    const int file = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, S_IRUSR | S_IWUSR);
    const bool ok = file >= 0;
    if (ok) ::close(file);
#endif
    if (!ok) return Status(StatusCode::kInternal, "cannot create " + utf8_path);
    return Status::Ok();
}

Status replaceFileDurably(const std::string& utf8_path, const std::string& bytes,
                          FileAccess access) {
    const fs::path target = fs::u8path(utf8_path);
    std::random_device rd;
    fs::path tmp = target;
    tmp += fs::u8path(".tmp-" + std::to_string(rd()));
    Status st = access == FileAccess::kPrivate ? createPrivateFile(tmp.u8string()) : Status::Ok();
    if (st.ok()) st = writeFileDurably(tmp.u8string(), bytes);
    if (st.ok()) {
        std::error_code ec;
        renameWithRetry(tmp, target, ec);
        if (!ec) return Status::Ok();
        st = Status(StatusCode::kInternal, "cannot replace " + utf8_path + ": " + ec.message());
    }
    std::error_code ignored;
    fs::remove(tmp, ignored);
    return st;
}

}  // namespace station
}  // namespace oi
