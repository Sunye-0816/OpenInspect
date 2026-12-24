// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// tls_certificate.h 的 localHostNames 和 isCertificateName。问系统要网卡地址，和 OpenSSL
// 无关，单独放。
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// 顺序不能换：iphlpapi.h 要前面几个。
// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
// clang-format on
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "tls_certificate.h"

namespace oi {
namespace station {
namespace {

void add(std::vector<std::string>* names, const std::string& name) {
    if (!isCertificateName(name)) return;
    if (std::find(names->begin(), names->end(), name) == names->end()) names->push_back(name);
}

// 点分十进制；回环地址、169.254.x.x、0.0.0.0 返回空。
std::string usefulIpv4(const in_addr& address) {
    const std::uint32_t host = ntohl(address.s_addr);
    if (host == 0 || (host >> 24) == 127 || (host >> 16) == 0xA9FE) return "";
    return std::to_string(host >> 24) + "." + std::to_string((host >> 16) & 255) + "." +
           std::to_string((host >> 8) & 255) + "." + std::to_string(host & 255);
}

#if defined(_WIN32)
std::string computerName() {
    // DNS 名字最长 63 个字符。
    wchar_t text[256] = {};
    DWORD size = 256;
    if (!GetComputerNameExW(ComputerNameDnsHostname, text, &size)) return "";
    std::string name;
    for (DWORD i = 0; i < size; ++i) {
        if (text[i] > 0x7E) return "";  // 只要英文的，见 isCertificateName
        name += static_cast<char>(text[i]);
    }
    return name;
}

void addAddresses(std::vector<std::string>* names) {
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 16 * 1024;
    // 放得下的缓冲区大小由系统告诉；两次之间网卡可能又多了，所以多试几次。按 8 字节对齐。
    for (int i = 0; i < 3; ++i) {
        std::vector<std::uint64_t> buffer(size / 8 + 1);
        auto* first = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        const ULONG code = GetAdaptersAddresses(AF_INET, flags, nullptr, first, &size);
        if (code == ERROR_BUFFER_OVERFLOW) continue;
        if (code != NO_ERROR) return;
        for (const auto* a = first; a != nullptr; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            for (const auto* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
                if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
                const auto* v4 = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
                add(names, usefulIpv4(v4->sin_addr));
            }
        }
        return;
    }
}
#else
std::string computerName() {
    char text[256] = {};
    if (gethostname(text, sizeof(text) - 1) != 0) return "";
    return text;
}

void addAddresses(std::vector<std::string>* names) {
    ifaddrs* first = nullptr;
    if (getifaddrs(&first) != 0) return;
    for (const ifaddrs* a = first; a != nullptr; a = a->ifa_next) {
        if (a->ifa_addr == nullptr || a->ifa_addr->sa_family != AF_INET ||
            (a->ifa_flags & IFF_UP) == 0) {
            continue;
        }
        const auto* v4 = reinterpret_cast<const sockaddr_in*>(a->ifa_addr);
        add(names, usefulIpv4(v4->sin_addr));
    }
    freeifaddrs(first);
}
#endif

bool isIpAddress(const std::string& text) {
    in6_addr v6{};
    in_addr v4{};
    return inet_pton(AF_INET, text.c_str(), &v4) == 1 ||
           inet_pton(AF_INET6, text.c_str(), &v6) == 1;
}

}  // namespace

bool isCertificateName(const std::string& name) {
    if (name.empty() || name.size() > 253) return false;
    if (isIpAddress(name)) return true;
    std::size_t start = name.compare(0, 2, "*.") == 0 ? 2 : 0;
    std::size_t label = 0;
    bool letter = false;
    for (std::size_t i = start; i < name.size(); ++i) {
        const char c = name[i];
        const bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (c == '.') {
            if (label == 0 || label > 63) return false;
            label = 0;
            continue;
        }
        if (!alpha && !(c >= '0' && c <= '9') && c != '-' && c != '_') return false;
        letter = letter || alpha || c == '-' || c == '_';
        ++label;
    }
    // 全是数字和点的是写错的 IP 地址。
    return letter && label > 0 && label <= 63;
}

std::vector<std::string> localHostNames() {
    std::vector<std::string> names;
    add(&names, computerName());
    addAddresses(&names);
    return names;
}

}  // namespace station
}  // namespace oi
