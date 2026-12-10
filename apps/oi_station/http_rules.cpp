// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "http_rules.h"

#include <cstddef>
#include <string>
#include <vector>

namespace oi {
namespace station {
namespace {

char toLowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool equalsIgnoreCase(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (toLowerAscii(a[i]) != toLowerAscii(b[i])) return false;
    }
    return true;
}

bool isDigit(char c) { return c >= '0' && c <= '9'; }

bool isHexDigit(char c) { return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// 1~5 位数字。
bool isPort(const std::string& s) {
    if (s.empty() || s.size() > 5) return false;
    for (char c : s) {
        if (!isDigit(c)) return false;
    }
    return true;
}

// 点分十进制的 IPv4 地址：4 段，每段 1~3 位数字，不超过 255。
bool isIpv4(const std::string& s) {
    int parts = 0;
    std::size_t i = 0;
    while (true) {
        std::size_t j = i;
        int value = 0;
        while (j < s.size() && isDigit(s[j]) && j - i < 3) {
            value = value * 10 + (s[j] - '0');
            ++j;
        }
        if (j == i || value > 255) return false;
        ++parts;
        if (j == s.size()) return parts == 4;
        if (s[j] != '.' || parts == 4) return false;
        i = j + 1;
    }
}

// 方括号里的 IPv6 地址：只有十六进制数字、':' 和 '.'（结尾可以是 IPv4 写法），至少有一个 ':'。
// 不完整校验写法：要挡的是主机名，主机名里一定有这些字符以外的字母。
bool isIpv6Literal(const std::string& s) {
    if (s.empty()) return false;
    bool has_colon = false;
    for (char c : s) {
        if (c == ':') {
            has_colon = true;
        } else if (!isHexDigit(c) && c != '.') {
            return false;
        }
    }
    return has_colon;
}

std::vector<std::string> splitPath(const std::string& path) {
    std::vector<std::string> segments;
    std::size_t start = 0;
    while (true) {
        const std::size_t slash = path.find('/', start);
        segments.push_back(path.substr(start, slash - start));
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return segments;
}

}  // namespace

bool isAllowedHost(const std::string& host_header, const std::vector<std::string>& extra_names) {
    if (host_header.empty()) return false;
    if (host_header[0] == '[') {
        const std::size_t close = host_header.find(']');
        if (close == std::string::npos) return false;
        const std::string rest = host_header.substr(close + 1);
        if (!rest.empty() && !(rest[0] == ':' && isPort(rest.substr(1)))) return false;
        return isIpv6Literal(host_header.substr(1, close - 1));
    }
    const std::size_t colon = host_header.find(':');
    const std::string host = host_header.substr(0, colon);
    if (colon != std::string::npos && !isPort(host_header.substr(colon + 1))) return false;
    if (host.empty()) return false;
    if (isIpv4(host) || equalsIgnoreCase(host, "localhost")) return true;
    for (const auto& name : extra_names) {
        if (equalsIgnoreCase(host, name)) return true;
    }
    return false;
}

bool isLoopbackAddress(const std::string& address) {
    if (address == "::1") return true;
    std::string v4 = address;
    const std::string mapped_prefix = "::ffff:";
    if (v4.size() > mapped_prefix.size() &&
        equalsIgnoreCase(v4.substr(0, mapped_prefix.size()), mapped_prefix)) {
        v4 = v4.substr(mapped_prefix.size());
    }
    return isIpv4(v4) && v4.compare(0, 4, "127.") == 0;
}

bool isJsonContentType(const std::string& content_type) {
    std::string media = content_type.substr(0, content_type.find(';'));
    const auto not_space = [](char c) { return c != ' ' && c != '\t'; };
    std::size_t begin = 0;
    while (begin < media.size() && !not_space(media[begin])) ++begin;
    std::size_t end = media.size();
    while (end > begin && !not_space(media[end - 1])) --end;
    return equalsIgnoreCase(media.substr(begin, end - begin), "application/json");
}

bool parseBearerToken(const std::string& header, std::string* token) {
    constexpr std::size_t kMaxTokenChars = 256;
    const std::string scheme = "bearer";
    if (header.size() <= scheme.size() ||
        !equalsIgnoreCase(header.substr(0, scheme.size()), scheme) ||
        header[scheme.size()] != ' ') {
        return false;
    }
    std::size_t begin = scheme.size();
    while (begin < header.size() && header[begin] == ' ') ++begin;
    const std::string value = header.substr(begin);
    if (value.empty() || value.size() > kMaxTokenChars) return false;
    std::size_t i = 0;
    const auto is_token_char = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || isDigit(c) || c == '-' ||
               c == '.' || c == '_' || c == '~' || c == '+' || c == '/';
    };
    while (i < value.size() && is_token_char(value[i])) ++i;
    if (i == 0) return false;
    while (i < value.size() && value[i] == '=') ++i;
    if (i != value.size()) return false;
    *token = value;
    return true;
}

bool matchPathPattern(const std::string& pattern, const std::string& path) {
    const std::vector<std::string> want = splitPath(pattern);
    const std::vector<std::string> got = splitPath(path);
    if (want.size() != got.size()) return false;
    for (std::size_t i = 0; i < want.size(); ++i) {
        if (!want[i].empty() && want[i][0] == ':') {
            if (got[i].empty()) return false;
        } else if (want[i] != got[i]) {
            return false;
        }
    }
    return true;
}

}  // namespace station
}  // namespace oi
