// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "secure_random.h"

#include <cstddef>
#include <cstdint>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// windows.h 要在 bcrypt.h 之前
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <stdlib.h>
#else
#include <errno.h>
#include <sys/random.h>
#endif

namespace oi {
namespace station {

Status secureRandomBytes(void* out, std::size_t size) {
    if (size == 0) return Status::Ok();
    auto* p = static_cast<std::uint8_t*>(out);
#if defined(_WIN32)
    while (size > 0) {
        const ULONG chunk = size > 0x10000000u ? 0x10000000u : static_cast<ULONG>(size);
        const NTSTATUS st = BCryptGenRandom(nullptr, p, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        if (!BCRYPT_SUCCESS(st)) {
            return Status(StatusCode::kInternal,
                          "BCryptGenRandom failed: " + std::to_string(static_cast<long>(st)));
        }
        p += chunk;
        size -= chunk;
    }
#elif defined(__APPLE__)
    arc4random_buf(p, size);  // 由内核的熵源播种，不会失败
#else
    while (size > 0) {
        const ssize_t n = getrandom(p, size, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return Status(StatusCode::kInternal,
                          "getrandom failed: errno " + std::to_string(static_cast<int>(errno)));
        }
        p += n;
        size -= static_cast<std::size_t>(n);
    }
#endif
    return Status::Ok();
}

Status secureRandomHex(std::size_t size, std::string* out) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string bytes(size, '\0');
    const Status st = secureRandomBytes(&bytes[0], size);
    if (!st.ok()) return st;
    out->clear();
    for (const char c : bytes) {
        const auto b = static_cast<unsigned char>(c);
        *out += kHex[b >> 4];
        *out += kHex[b & 0x0F];
    }
    return Status::Ok();
}

}  // namespace station
}  // namespace oi
