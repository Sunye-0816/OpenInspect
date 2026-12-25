// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "shared_block.h"

#include <random>
#include <system_error>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace oi {
namespace python {
namespace {

Status systemError(const std::string& what, int code) {
    return Status(StatusCode::kUnavailable, what + ": " + std::system_category().message(code));
}

// macOS 上名字最多 31 个字符。
std::string randomName(const char* prefix) {
    std::random_device random;
    std::string name = prefix;
    for (int i = 0; i < 24; ++i) name += "0123456789abcdef"[random() % 16];
    return name;
}

}  // namespace

#if defined(_WIN32)

Status SharedBlock::create(std::size_t size, std::unique_ptr<SharedBlock>* out) {
    std::unique_ptr<SharedBlock> block(new SharedBlock());
    block->name_ = randomName("Local\\oi-");
    const auto bytes = static_cast<unsigned long long>(size);
    block->mapping_ = CreateFileMappingA(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(bytes >> 32),
        static_cast<DWORD>(bytes & 0xffffffffu), block->name_.c_str());
    if (block->mapping_ == nullptr || GetLastError() == ERROR_ALREADY_EXISTS) {
        return systemError("cannot create shared memory", static_cast<int>(GetLastError()));
    }
    block->data_ =
        static_cast<std::uint8_t*>(MapViewOfFile(block->mapping_, FILE_MAP_ALL_ACCESS, 0, 0, size));
    if (block->data_ == nullptr) {
        return systemError("cannot map shared memory", static_cast<int>(GetLastError()));
    }
    block->size_ = size;
    *out = std::move(block);
    return Status::Ok();
}

SharedBlock::~SharedBlock() {
    if (data_ != nullptr) UnmapViewOfFile(data_);
    if (mapping_ != nullptr) CloseHandle(mapping_);
}

void SharedBlock::dropName() {}

#else

Status SharedBlock::create(std::size_t size, std::unique_ptr<SharedBlock>* out) {
    std::unique_ptr<SharedBlock> block(new SharedBlock());
    block->name_ = randomName("/oi-");
    const int fd = ::shm_open(block->name_.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return systemError("cannot create shared memory", errno);
    block->named_ = true;
    int error = ::ftruncate(fd, static_cast<off_t>(size)) == 0 ? 0 : errno;
#if defined(__linux__)
    // 现在就把内存占下来：/dev/shm 满了的话在这里报错，不然写到一半会收到 SIGBUS。
    if (error == 0) error = ::posix_fallocate(fd, 0, static_cast<off_t>(size));
#endif
    if (error == 0) {
        void* data = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED) {
            error = errno;
        } else {
            block->data_ = static_cast<std::uint8_t*>(data);
            block->size_ = size;
        }
    }
    ::close(fd);
    if (error != 0) return systemError("cannot create shared memory", error);
    *out = std::move(block);
    return Status::Ok();
}

SharedBlock::~SharedBlock() {
    if (data_ != nullptr) ::munmap(data_, size_);
    dropName();
}

void SharedBlock::dropName() {
    if (named_) ::shm_unlink(name_.c_str());
    named_ = false;
}

#endif

}  // namespace python
}  // namespace oi
