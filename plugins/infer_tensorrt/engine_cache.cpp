// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "engine_cache.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace oi {
namespace infer_tensorrt {
namespace {

constexpr char kMagic[8] = {'O', 'I', 'T', 'R', 'T', 'C', '0', '1'};
constexpr char kExtension[] = ".oitrt";
// 正常的文件远小于它（几百 MB），超过的一定是坏的，不为它分配内存。
constexpr std::uint64_t kMaxPayload = 8ull << 30;

// 每次并进 8 个字节：换掉任何一个字，结果一定不同。
std::uint64_t hashBytes(const std::string& data, std::uint64_t seed) {
    constexpr std::uint64_t kPrime = 0x9E3779B97F4A7C15ull;
    std::uint64_t h = seed ^ (data.size() * kPrime);
    std::size_t i = 0;
    for (; i + 8 <= data.size(); i += 8) {
        std::uint64_t word = 0;
        std::memcpy(&word, data.data() + i, 8);
        h = (h ^ word) * kPrime;
        h ^= h >> 32;
    }
    std::uint64_t tail = 0;
    std::memcpy(&tail, data.data() + i, data.size() - i);
    h = (h ^ tail) * kPrime;
    return h ^ (h >> 29);
}

std::string hex(std::uint64_t value) {
    static const char kDigits[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i, value >>= 4)
        out[static_cast<std::size_t>(i)] = kDigits[value & 15];
    return out;
}

void appendU64(std::string* out, std::uint64_t value) {
    char bytes[8];
    std::memcpy(bytes, &value, 8);
    out->append(bytes, 8);
}

bool readU64(std::istream& in, std::uint64_t* value) {
    char bytes[8];
    if (!in.read(bytes, 8)) return false;
    std::memcpy(value, bytes, 8);
    return true;
}

fs::path pathOf(const std::string& dir, const std::string& key) {
    return fs::u8path(dir) / (fingerprint(key) + kExtension);
}

}  // namespace

std::string fingerprint(const std::string& data) {
    return hex(hashBytes(data, 0x6F70656E696E7370ull)) +
           hex(hashBytes(data, 0x74656E736F727274ull));
}

// 文件：标记、key 的长度、内容的长度、内容的校验值、key、内容。只在本机用，不管字节序。
bool EngineCache::read(const std::string& key, std::string* data) const {
    data->clear();
    if (dir_.empty()) return false;
    const fs::path path = pathOf(dir_, key);
    {
        std::ifstream in(path, std::ios::binary);
        if (!in) return false;
        char magic[sizeof(kMagic)];
        std::uint64_t key_size = 0, size = 0, checksum = 0;
        if (!in.read(magic, sizeof(magic)) || std::memcmp(magic, kMagic, sizeof(kMagic)) != 0 ||
            !readU64(in, &key_size) || !readU64(in, &size) || !readU64(in, &checksum) ||
            key_size != key.size() || size > kMaxPayload) {
            return false;
        }
        std::string stored_key(key.size(), '\0');
        if (!in.read(stored_key.data(), static_cast<std::streamsize>(key.size())) ||
            stored_key != key) {
            return false;
        }
        std::error_code ec;
        const std::uint64_t file_size = fs::file_size(path, ec);
        if (ec || file_size != sizeof(kMagic) + 24 + key_size + size) return false;
        data->resize(static_cast<std::size_t>(size));
        if (!in.read(data->data(), static_cast<std::streamsize>(size)) ||
            hashBytes(*data, 0) != checksum) {
            data->clear();
            return false;
        }
    }
    // 记下刚用过，prune 先删别的。
    std::error_code ec;
    fs::last_write_time(path, fs::file_time_type::clock::now(), ec);
    return true;
}

Status EngineCache::write(const std::string& key, const std::string& data) const {
    if (dir_.empty()) return Status::Ok();
    std::error_code ec;
    fs::create_directories(fs::u8path(dir_), ec);
    if (ec) return {StatusCode::kInternal, "cannot create '" + dir_ + "': " + ec.message()};

    std::string header(kMagic, sizeof(kMagic));
    appendU64(&header, key.size());
    appendU64(&header, data.size());
    appendU64(&header, hashBytes(data, 0));
    header += key;

    // 先写临时文件再改名，别的进程看不到写了一半的。
    const fs::path path = pathOf(dir_, key);
    fs::path temp = path;
    temp += "." + hex(std::random_device{}()) + ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(header.data(), static_cast<std::streamsize>(header.size()));
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        out.close();
        if (!out) {
            fs::remove(temp, ec);
            return {StatusCode::kInternal, "cannot write '" + temp.u8string() + "'"};
        }
    }
    fs::rename(temp, path, ec);
    if (ec) {
        const std::string reason = ec.message();
        fs::remove(temp, ec);
        return {StatusCode::kInternal, "cannot write '" + path.u8string() + "': " + reason};
    }
    return Status::Ok();
}

void EngineCache::remove(const std::string& key) const {
    if (dir_.empty()) return;
    std::error_code ec;
    fs::remove(pathOf(dir_, key), ec);
}

void EngineCache::prune(std::uint64_t max_bytes) const {
    if (dir_.empty()) return;
    struct File {
        fs::path path;
        std::uint64_t size;
        fs::file_time_type time;
    };
    std::vector<File> files;
    std::uint64_t total = 0;
    std::error_code ec;
    for (fs::directory_iterator it(fs::u8path(dir_), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code file_ec;
        const fs::path& path = it->path();
        const fs::file_time_type time = fs::last_write_time(path, file_ec);
        if (file_ec) continue;
        if (path.extension() == ".tmp") {
            // 写到一半断电留下的。一小时以内的可能别的进程正在写。
            if (fs::file_time_type::clock::now() - time > std::chrono::hours(1)) {
                fs::remove(path, file_ec);
            }
            continue;
        }
        if (path.extension() != kExtension) continue;
        const std::uint64_t size = fs::file_size(path, file_ec);
        if (file_ec) continue;
        files.push_back({path, size, time});
        total += size;
    }
    std::sort(files.begin(), files.end(),
              [](const File& a, const File& b) { return a.time < b.time; });
    for (const File& file : files) {
        if (total <= max_bytes) break;
        if (fs::remove(file.path, ec)) total -= file.size;
    }
}

}  // namespace infer_tensorrt
}  // namespace oi
