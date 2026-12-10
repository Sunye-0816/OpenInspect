// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "password_hash.h"

#include <monocypher.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "base64.h"
#include "secure_random.h"

namespace oi {
namespace station {
namespace {

// CMake 定义了 MONOCYPHER_CPP_NAMESPACE=oi_monocypher，Monocypher 按 C++ 编译、放在这个命名空间里。
namespace mc = ::oi_monocypher;

constexpr std::uint32_t kMaxMemoryKib = 1048576;  // 1 GiB
constexpr std::uint32_t kMaxPasses = 64;
constexpr std::uint32_t kMaxLanes = 64;
constexpr std::size_t kMinSaltBytes = 8;
constexpr std::size_t kMaxSaltBytes = 64;
constexpr std::size_t kMinHashBytes = 16;
constexpr std::size_t kMaxHashBytes = 64;
// 账号文件里的密码最多 128 字节，更长的输入不可能对得上，不去算哈希。
constexpr std::size_t kMaxPasswordBytes = 4096;

struct ParsedHash {
    Argon2Params params;
    std::vector<std::uint8_t> salt;
    std::vector<std::uint8_t> hash;
};

bool paramsInRange(const Argon2Params& p) {
    return p.lanes >= 1 && p.lanes <= kMaxLanes && p.passes >= 1 && p.passes <= kMaxPasses &&
           p.memory_kib >= 8 * p.lanes && p.memory_kib <= kMaxMemoryKib;
}

// 十进制无符号整数，不带正负号，除了 "0" 本身不带前导 0，不超过 limit。
bool parseDecimal(const std::string& s, std::uint32_t limit, std::uint32_t* out) {
    if (s.empty() || s.size() > 10 || (s.size() > 1 && s[0] == '0')) return false;
    std::uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<std::uint64_t>(c - '0');
    }
    if (v > limit) return false;
    *out = static_cast<std::uint32_t>(v);
    return true;
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (true) {
        const std::size_t pos = s.find(sep, start);
        parts.push_back(s.substr(start, pos - start));
        if (pos == std::string::npos) break;
        start = pos + 1;
    }
    return parts;
}

bool startsWith(const std::string& s, const char* prefix) {
    return s.compare(0, std::char_traits<char>::length(prefix), prefix) == 0;
}

bool parsePhc(const std::string& phc, ParsedHash* out) {
    // "$argon2id$v=19$m=65536,t=3,p=4$<盐>$<哈希>" 按 '$' 分开是 6 段，第一段为空。
    const std::vector<std::string> parts = split(phc, '$');
    if (parts.size() != 6 || !parts[0].empty() || parts[1] != "argon2id" || parts[2] != "v=19") {
        return false;
    }
    const std::vector<std::string> kv = split(parts[3], ',');
    if (kv.size() != 3 || !startsWith(kv[0], "m=") || !startsWith(kv[1], "t=") ||
        !startsWith(kv[2], "p=")) {
        return false;
    }
    ParsedHash h;
    if (!parseDecimal(kv[0].substr(2), kMaxMemoryKib, &h.params.memory_kib) ||
        !parseDecimal(kv[1].substr(2), kMaxPasses, &h.params.passes) ||
        !parseDecimal(kv[2].substr(2), kMaxLanes, &h.params.lanes) || !paramsInRange(h.params)) {
        return false;
    }
    if (!decodeBase64(parts[4], Base64Alphabet::kStandard, &h.salt) ||
        !decodeBase64(parts[5], Base64Alphabet::kStandard, &h.hash)) {
        return false;
    }
    if (h.salt.size() < kMinSaltBytes || h.salt.size() > kMaxSaltBytes ||
        h.hash.size() < kMinHashBytes || h.hash.size() > kMaxHashBytes) {
        return false;
    }
    *out = std::move(h);
    return true;
}

Status computeArgon2id(const std::string& password, const Argon2Params& params,
                       const std::vector<std::uint8_t>& salt, std::vector<std::uint8_t>* hash) {
    // 工作区每块 1 KiB，按 8 字节对齐（Monocypher 的要求）。
    std::vector<std::uint64_t> work;
    try {
        work.resize(static_cast<std::size_t>(params.memory_kib) * 128);
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::kUnavailable, "not enough memory to compute a password hash");
    }
    mc::crypto_argon2_config config{};
    config.algorithm = CRYPTO_ARGON2_ID;
    config.nb_blocks = params.memory_kib;
    config.nb_passes = params.passes;
    config.nb_lanes = params.lanes;
    mc::crypto_argon2_inputs inputs{};
    inputs.pass = reinterpret_cast<const std::uint8_t*>(password.data());
    inputs.pass_size = static_cast<std::uint32_t>(password.size());
    inputs.salt = salt.data();
    inputs.salt_size = static_cast<std::uint32_t>(salt.size());
    mc::crypto_argon2(hash->data(), static_cast<std::uint32_t>(hash->size()), work.data(), config,
                      inputs, mc::crypto_argon2_no_extras);
    mc::crypto_wipe(work.data(), work.size() * sizeof(std::uint64_t));
    return Status::Ok();
}

}  // namespace

Status hashPasswordWithSalt(const std::string& password, const Argon2Params& params,
                            const std::vector<std::uint8_t>& salt, std::string* phc) {
    if (!paramsInRange(params)) {
        return Status(StatusCode::kInvalidArgument,
                      "Argon2id parameters out of range (m 8*p..1048576 KiB, t 1..64, p 1..64)");
    }
    if (salt.size() < kMinSaltBytes || salt.size() > kMaxSaltBytes) {
        return Status(StatusCode::kInvalidArgument, "the salt must be 8..64 bytes");
    }
    if (password.size() > kMaxPasswordBytes) {
        return Status(StatusCode::kInvalidArgument, "the password is too long");
    }
    std::vector<std::uint8_t> hash(kPasswordHashBytes);
    const Status st = computeArgon2id(password, params, salt, &hash);
    if (!st.ok()) return st;
    *phc = "$argon2id$v=19$m=" + std::to_string(params.memory_kib) +
           ",t=" + std::to_string(params.passes) + ",p=" + std::to_string(params.lanes) + "$" +
           encodeBase64(salt.data(), salt.size(), Base64Alphabet::kStandard) + "$" +
           encodeBase64(hash.data(), hash.size(), Base64Alphabet::kStandard);
    return Status::Ok();
}

Status hashPassword(const std::string& password, const Argon2Params& params, std::string* phc) {
    std::vector<std::uint8_t> salt(kPasswordSaltBytes);
    const Status st = secureRandomBytes(salt.data(), salt.size());
    if (!st.ok()) return st;
    return hashPasswordWithSalt(password, params, salt, phc);
}

bool isValidPasswordHash(const std::string& phc) {
    ParsedHash h;
    return parsePhc(phc, &h);
}

bool verifyPassword(const std::string& password, const std::string& phc) {
    if (password.size() > kMaxPasswordBytes) return false;
    ParsedHash h;
    if (!parsePhc(phc, &h)) return false;
    std::vector<std::uint8_t> got(h.hash.size());
    if (!computeArgon2id(password, h.params, h.salt, &got).ok()) return false;
    // 不提前结束的比较，耗时和哪一位不同无关。
    std::uint8_t diff = 0;
    for (std::size_t i = 0; i < got.size(); ++i) {
        diff = static_cast<std::uint8_t>(diff | (got[i] ^ h.hash[i]));
    }
    return diff == 0;
}

void wipeString(std::string* s) {
    if (!s->empty()) mc::crypto_wipe(&(*s)[0], s->size());
    s->clear();
}

}  // namespace station
}  // namespace oi
