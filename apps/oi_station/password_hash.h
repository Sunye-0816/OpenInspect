// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 账号文件里的密码哈希（docs/api/service-api.md 第 2 节“账号文件”）：Argon2id，写成通用的 PHC
// 字符串
// "$argon2id$v=19$m=<内存 KiB>,t=<遍数>,p=<通道数>$<盐>$<哈希>"，盐和哈希用标准 base64 字母表、不补
// '='。 用 Monocypher 计算（third_party/monocypher）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "oi/status.h"

namespace oi {
namespace station {

// Argon2id 的参数。默认值是 RFC 9106 第 4 节的第二推荐参数：64 MiB、3 遍、4 通道。
struct Argon2Params {
    std::uint32_t memory_kib = 65536;  // m
    std::uint32_t passes = 3;          // t
    std::uint32_t lanes = 4;           // p
};

constexpr std::size_t kPasswordSaltBytes = 16;
constexpr std::size_t kPasswordHashBytes = 32;

// 用操作系统的随机数生成 16 字节的盐，算出 32 字节的哈希，写成 PHC 字符串。
// 参数超出 isValidPasswordHash() 认的范围时返回 kInvalidArgument；内存不够返回 kUnavailable。
Status hashPassword(const std::string& password, const Argon2Params& params, std::string* phc);

// 同上，但盐由调用方给（8~64 字节），测试用已知答案。
Status hashPasswordWithSalt(const std::string& password, const Argon2Params& params,
                            const std::vector<std::uint8_t>& salt, std::string* phc);

// PHC 字符串的格式和参数是否在允许的范围内：只认 argon2id 和 v=19；m 在 8×p ~ 1048576（1
// GiB）之间， t 在 1~64，p 在 1~64；盐 8~64 字节，哈希 16~64
// 字节。范围是为了挡住写坏的账号文件让服务一次分配 太多内存，不影响以后调高参数。
bool isValidPasswordHash(const std::string& phc);

// 按 PHC 字符串里的参数和盐重新计算，用不提前结束的比较对比哈希。格式不对、算不出来时返回 false。
bool verifyPassword(const std::string& password, const std::string& phc);

// 把用完的明文密码清零（不会被编译器优化掉）再清空。
void wipeString(std::string* s);

}  // namespace station
}  // namespace oi
