// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "upload_store.h"

#include <filesystem>
#include <system_error>
#include <utility>
#include <vector>

#include "secure_random.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

Status randomId(std::string* out) {
    unsigned char bytes[8];
    const Status st = secureRandomBytes(bytes, sizeof(bytes));
    if (!st.ok()) return st;
    static const char kHex[] = "0123456789abcdef";
    out->clear();
    for (const unsigned char b : bytes) {
        *out += kHex[b >> 4];
        *out += kHex[b & 0x0F];
    }
    return Status::Ok();
}

void removeFile(const std::string& utf8_path) {
    std::error_code ignored;
    fs::remove(fs::u8path(utf8_path), ignored);
}

}  // namespace

std::uint64_t freeDiskBytes(const std::string& utf8_dir) {
    std::error_code ec;
    fs::path dir = fs::absolute(fs::u8path(utf8_dir), ec);
    if (ec) return 0;
    while (!fs::exists(dir, ec) && dir.has_relative_path()) dir = dir.parent_path();
    const fs::space_info space = fs::space(dir, ec);
    return ec ? 0 : static_cast<std::uint64_t>(space.available);
}

UploadStore::Receiver::Receiver(UploadStore& store, Upload upload, std::uint64_t expected)
    : store_(store), upload_(std::move(upload)), expected_(expected) {}

UploadStore::Receiver::~Receiver() {
    if (!finished_) {
        file_.close();
        removeFile(upload_.path);
    }
    std::lock_guard<std::mutex> lock(store_.mutex_);
    --store_.active_;
    store_.active_bytes_ -= expected_;
}

Status UploadStore::Receiver::write(const char* data, std::size_t size) {
    const Status st = file_.write(data, size);
    if (st.ok()) upload_.size_bytes += size;
    return st;
}

Status UploadStore::Receiver::finish(Upload* out) {
    if (upload_.size_bytes != expected_) {
        return Status(StatusCode::kInvalidArgument, "the upload ended early");
    }
    const Status st = file_.finish();
    if (!st.ok()) return st;
    upload_.time = store_.now();
    std::lock_guard<std::mutex> lock(store_.mutex_);
    store_.uploads_[upload_.id] = upload_;
    finished_ = true;
    *out = upload_;
    return Status::Ok();
}

UploadStore::UploadStore(UploadStoreOptions options) : options_(std::move(options)) {}

std::chrono::system_clock::time_point UploadStore::now() const {
    return options_.clock ? options_.clock() : std::chrono::system_clock::now();
}

std::uint64_t UploadStore::freeBytes() const {
    return options_.free_bytes ? options_.free_bytes() : freeDiskBytes(options_.dir);
}

void UploadStore::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    uploads_.clear();
    if (options_.dir.empty()) return;
    std::error_code ec;
    fs::remove_all(fs::u8path(options_.dir), ec);
}

Status UploadStore::begin(const std::string& name, const std::string& user, std::uint64_t size,
                          std::unique_ptr<Receiver>* out, std::string* reason) {
    reason->clear();
    Upload upload;
    Status st = randomId(&upload.id);
    if (!st.ok()) return st;
    upload.name = name;
    upload.uploaded_by = user;
    const fs::path dir = fs::u8path(options_.dir);
    upload.path = (dir / upload.id).u8string();
    std::unique_ptr<Receiver> receiver;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_ >= options_.max_active) {
            *reason = "too_many_uploads";
            return Status(StatusCode::kUnavailable,
                          "too many uploads at the same time, wait for "
                          "one to finish");
        }
        // 正在收的几个按全长算，不管已经写了多少：宁可早一点报盘满。
        if (freeBytes() < size + active_bytes_ + options_.keep_free_bytes) {
            *reason = "disk_full";
            return Status(StatusCode::kFailedPrecondition,
                          "not enough free disk space for a file of " + std::to_string(size) +
                              " bytes in " + options_.dir);
        }
        receiver.reset(new Receiver(*this, std::move(upload), size));
        ++active_;
        active_bytes_ += size;
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        return Status(StatusCode::kInternal,
                      "cannot create the directory " + options_.dir + ": " + ec.message());
    }
    st = receiver->file_.open(receiver->upload_.path);
    if (!st.ok()) return st;
    *out = std::move(receiver);
    return Status::Ok();
}

bool UploadStore::find(const std::string& id, Upload* out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = uploads_.find(id);
    if (it == uploads_.end()) return false;
    *out = it->second;
    return true;
}

void UploadStore::remove(const std::string& id) {
    std::string path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = uploads_.find(id);
        if (it == uploads_.end()) return;
        path = it->second.path;
        uploads_.erase(it);
    }
    removeFile(path);
}

void UploadStore::sweep() {
    std::vector<std::string> expired;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto limit = now() - options_.lifetime;
        for (const auto& item : uploads_) {
            if (item.second.time < limit) expired.push_back(item.first);
        }
    }
    for (const auto& id : expired) remove(id);
}

}  // namespace station
}  // namespace oi
