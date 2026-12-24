// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "http_rules.h"

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "utf8_text.h"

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

std::string toLowerAscii(std::string s) {
    for (char& c : s) c = toLowerAscii(c);
    return s;
}

// "主机[:端口]"（IPv6 地址带方括号）拆成小写的主机和端口；没写端口时用 default_port。
bool splitAuthority(const std::string& authority, int default_port, std::string* host, int* port) {
    std::string h;
    std::string p;
    if (!authority.empty() && authority[0] == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string::npos) return false;
        h = authority.substr(0, close + 1);
        const std::string rest = authority.substr(close + 1);
        if (!rest.empty()) {
            if (rest[0] != ':') return false;
            p = rest.substr(1);
        }
    } else {
        const std::size_t colon = authority.find(':');
        h = authority.substr(0, colon);
        if (colon != std::string::npos) p = authority.substr(colon + 1);
    }
    if (h.empty() || h.find_first_of("/?#@ ") != std::string::npos) return false;
    int value = default_port;
    if (!p.empty()) {
        if (!isPort(p)) return false;
        value = 0;
        for (char c : p) value = value * 10 + (c - '0');
        if (value > 65535) return false;
    }
    *host = toLowerAscii(h);
    *port = value;
    return true;
}

std::string trimTrailingSlash(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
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

// Windows 的设备名：第一个 '.' 以前的部分（去掉结尾的空格）是 CON、PRN、AUX、NUL、CONIN$、
// CONOUT$、COM0~COM9、LPT0~LPT9 或者 COM、LPT 加上标的 ¹²³，不分大小写。打开这样的路径打开的是
// 设备（例如工控机上接着设备的串口 COM1），不是界面目录里的文件。
bool isWindowsDeviceName(const std::string& segment) {
    std::string base = segment.substr(0, segment.find('.'));
    while (!base.empty() && base.back() == ' ') base.pop_back();
    base = toLowerAscii(base);
    if (base == "con" || base == "prn" || base == "aux" || base == "nul" || base == "conin$" ||
        base == "conout$") {
        return true;
    }
    if (base.compare(0, 3, "com") != 0 && base.compare(0, 3, "lpt") != 0) return false;
    const std::string number = base.substr(3);
    return (number.size() == 1 && isDigit(number[0])) || number == "\xC2\xB9" ||
           number == "\xC2\xB2" || number == "\xC2\xB3";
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

bool isAllowedOrigin(const std::string& origin, const std::string& host_header, bool secure,
                     const std::vector<std::string>& extra_origins) {
    const std::string wanted = trimTrailingSlash(origin);
    for (const auto& extra : extra_origins) {
        if (!wanted.empty() && equalsIgnoreCase(wanted, trimTrailingSlash(extra))) return true;
    }
    const std::string lower = toLowerAscii(origin);
    int default_port = 0;
    std::size_t authority_begin = 0;
    if (lower.compare(0, 7, "http://") == 0) {
        default_port = 80;
        authority_begin = 7;
    } else if (lower.compare(0, 8, "https://") == 0) {
        default_port = 443;
        authority_begin = 8;
    } else {
        return false;  // 包括 "null"（本地文件、沙箱里的页面）
    }
    // 加密的连接只收加密的网页。反过来，不加密的连接上来了 https 的网页，是前面有一台解密的代理。
    if (secure && default_port != 443) return false;
    std::string origin_host;
    int origin_port = 0;
    std::string host;
    int port = 0;
    return splitAuthority(origin.substr(authority_begin), default_port, &origin_host,
                          &origin_port) &&
           splitAuthority(host_header, secure ? 443 : 80, &host, &port) && origin_host == host &&
           origin_port == port;
}

std::string httpsUrl(const std::string& host_header, int port, const std::string& target) {
    std::string host;
    int unused = 0;
    if (!splitAuthority(host_header, 80, &host, &unused)) host = "localhost";
    std::string url = "https://" + host;
    if (port != 443) url += ":" + std::to_string(port);
    // 请求行里的路径一定以 '/' 开头；不是的话（代理用的完整地址、"*"）回首页。
    return url + (target.empty() || target.front() != '/' ? "/" : target);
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

bool isMediaType(const std::string& content_type, const std::string& media_type) {
    std::string media = content_type.substr(0, content_type.find(';'));
    const auto not_space = [](char c) { return c != ' ' && c != '\t'; };
    std::size_t begin = 0;
    while (begin < media.size() && !not_space(media[begin])) ++begin;
    std::size_t end = media.size();
    while (end > begin && !not_space(media[end - 1])) --end;
    return equalsIgnoreCase(media.substr(begin, end - begin), media_type);
}

bool isJsonContentType(const std::string& content_type) {
    return isMediaType(content_type, "application/json");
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

bool isApiPath(const std::string& path) {
    return path == "/api" || path.compare(0, 5, "/api/") == 0;
}

bool parseUiPath(const std::string& path, UiPath* out) {
    if (path.empty() || path[0] != '/' || !isValidUtf8(path)) return false;
    const std::vector<std::string> parts = splitPath(path.substr(1));
    UiPath parsed;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::string& part = parts[i];
        if (part.empty()) {
            if (i + 1 != parts.size()) return false;  // 只有结尾的 '/' 后面可以是空的
            continue;
        }
        if (part[0] == '.' || part.back() == '.' || part.back() == ' ') return false;
        for (char c : part) {
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x20 || byte == 0x7F || c == '\\' || c == ':') return false;
        }
        if (isWindowsDeviceName(part)) return false;
        parsed.segments.push_back(part);
    }
    parsed.has_extension = !parts.back().empty() && parts.back().find('.') != std::string::npos;
    *out = std::move(parsed);
    return true;
}

std::string uiContentType(const std::string& file_name) {
    struct Type {
        const char* extension;
        const char* content_type;
    };
    static const Type kTypes[] = {
        {"html", "text/html; charset=utf-8"},
        {"htm", "text/html; charset=utf-8"},
        {"js", "text/javascript; charset=utf-8"},
        {"mjs", "text/javascript; charset=utf-8"},
        {"css", "text/css; charset=utf-8"},
        {"txt", "text/plain; charset=utf-8"},
        {"json", "application/json"},
        {"map", "application/json"},
        {"webmanifest", "application/manifest+json"},
        {"wasm", "application/wasm"},
        {"svg", "image/svg+xml"},
        {"png", "image/png"},
        {"jpg", "image/jpeg"},
        {"jpeg", "image/jpeg"},
        {"bmp", "image/bmp"},
        {"gif", "image/gif"},
        {"webp", "image/webp"},
        {"ico", "image/x-icon"},
        {"woff", "font/woff"},
        {"woff2", "font/woff2"},
        {"ttf", "font/ttf"},
        {"otf", "font/otf"},
    };
    const std::size_t dot = file_name.rfind('.');
    if (dot != std::string::npos) {
        const std::string extension = toLowerAscii(file_name.substr(dot + 1));
        for (const auto& type : kTypes) {
            if (extension == type.extension) return type.content_type;
        }
    }
    return "application/octet-stream";
}

}  // namespace station
}  // namespace oi
