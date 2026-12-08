// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi/net.h 的实现：Windows 用 Winsock2，macOS、Linux 用 POSIX socket，平台差别都在这个文件里。
// socket 一直是非阻塞的，超时靠 select（Windows）或 poll（其它平台）等待。
#include "oi/net.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <string>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace oi {

namespace {

#if defined(_WIN32)
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
using NameLength = DWORD;
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
using NameLength = socklen_t;
#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;  // macOS 没有 MSG_NOSIGNAL，改用 socket 选项 SO_NOSIGPIPE
#endif
#endif

// 一次 send / recv 最多处理的字节数（Windows 的长度参数是 int）。
constexpr std::size_t kMaxChunk = std::size_t{1} << 30;

int lastSocketError() {
#if defined(_WIN32)
    return WSAGetLastError();
#else
    return errno;
#endif
}

bool isInterrupted(int error) {
#if defined(_WIN32)
    return error == WSAEINTR;
#else
    return error == EINTR;
#endif
}

bool isWouldBlock(int error) {
#if defined(_WIN32)
    return error == WSAEWOULDBLOCK;
#elif defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
    return error == EAGAIN || error == EWOULDBLOCK;
#else
    return error == EAGAIN;
#endif
}

// 非阻塞 connect 已经发起、还没完成。
bool isConnectInProgress(int error) {
#if defined(_WIN32)
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
#else
    return error == EINPROGRESS || error == EINTR;
#endif
}

// 客户端在 accept 之前就断开了，接着等下一个连接即可。
bool isTransientAcceptError(int error) {
#if defined(_WIN32)
    return error == WSAECONNRESET;
#else
    return error == ECONNABORTED || error == EPROTO;
#endif
}

// 常见错误的英文说明加系统错误码。不用 strerror 和 FormatMessage：前者不是线程安全的，
// 后者在中文 Windows 上返回本地代码页的文字，和 UTF-8 的消息混在一起会乱码。
std::string describeSocketError(int error) {
    const char* what = "socket error";
#if defined(_WIN32)
    switch (error) {
        case WSAECONNREFUSED:
            what = "connection refused";
            break;
        case WSAETIMEDOUT:
            what = "timed out";
            break;
        case WSAEHOSTUNREACH:
            what = "host unreachable";
            break;
        case WSAENETUNREACH:
            what = "network unreachable";
            break;
        case WSAENETDOWN:
            what = "network is down";
            break;
        case WSAECONNRESET:
            what = "connection reset by peer";
            break;
        case WSAECONNABORTED:
            what = "connection aborted";
            break;
        case WSAEADDRINUSE:
            what = "address already in use";
            break;
        case WSAEADDRNOTAVAIL:
            what = "address not available";
            break;
        case WSAEACCES:
            what = "permission denied";
            break;
        case WSAEAFNOSUPPORT:
            what = "address family not supported";
            break;
        case WSAENOTCONN:
            what = "not connected";
            break;
        case WSAESHUTDOWN:
            what = "connection shut down";
            break;
        case WSAEMFILE:
            what = "too many open sockets";
            break;
        case WSAENOBUFS:
            what = "no buffer space";
            break;
        default:
            break;
    }
#else
    switch (error) {
        case ECONNREFUSED:
            what = "connection refused";
            break;
        case ETIMEDOUT:
            what = "timed out";
            break;
        case EHOSTUNREACH:
            what = "host unreachable";
            break;
        case ENETUNREACH:
            what = "network unreachable";
            break;
        case ENETDOWN:
            what = "network is down";
            break;
        case ECONNRESET:
            what = "connection reset by peer";
            break;
        case ECONNABORTED:
            what = "connection aborted";
            break;
        case EADDRINUSE:
            what = "address already in use";
            break;
        case EADDRNOTAVAIL:
            what = "address not available";
            break;
        case EACCES:
            what = "permission denied";
            break;
        case EAFNOSUPPORT:
            what = "address family not supported";
            break;
        case ENOTCONN:
            what = "not connected";
            break;
        case EPIPE:
            what = "broken pipe";
            break;
        case EMFILE:
            what = "too many open files";
            break;
        case ENOBUFS:
            what = "no buffer space";
            break;
        default:
            break;
    }
#endif
    return std::string(what) + " (error " + std::to_string(error) + ")";
}

std::string describeResolveError(int code) {
#if defined(_WIN32)
    return "getaddrinfo error " + std::to_string(code);
#else
    return std::string(gai_strerror(code)) + " (getaddrinfo error " + std::to_string(code) + ")";
#endif
}

// Winsock 只初始化一次。不调用 WSACleanup，进程退出时由系统回收，免得和别的静态对象的析构顺序冲突。
Status ensureSocketsReady() {
#if defined(_WIN32)
    static const int startup_error = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data);
    }();
    if (startup_error != 0) {
        return {StatusCode::kUnavailable,
                "cannot initialize Winsock (error " + std::to_string(startup_error) + ")"};
    }
#endif
    return Status::Ok();
}

void closeSocket(NativeSocket s) {
#if defined(_WIN32)
    ::closesocket(s);
#else
    ::close(s);
#endif
}

// 设为非阻塞；在 macOS、Linux 上执行子进程时自动关闭，macOS 上关掉 SIGPIPE。
// 成功返回 0，失败返回系统错误码。
int prepareSocket(NativeSocket s) {
#if defined(_WIN32)
    u_long non_blocking = 1;
    // FIONBIO 是超出 long 范围的无符号常量，显式转换免得 MSVC 报符号转换警告。
    if (::ioctlsocket(s, static_cast<long>(FIONBIO), &non_blocking) != 0) return lastSocketError();
#else
    const int flags = ::fcntl(s, F_GETFL, 0);
    if (flags < 0 || ::fcntl(s, F_SETFL, flags | O_NONBLOCK) != 0) return errno;
    const int fd_flags = ::fcntl(s, F_GETFD, 0);
    if (fd_flags < 0 || ::fcntl(s, F_SETFD, fd_flags | FD_CLOEXEC) != 0) return errno;
#if defined(SO_NOSIGPIPE)
    const int one = 1;
    if (::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) != 0) return errno;
#endif
#endif
    return 0;
}

// 创建一个准备好的 TCP socket；失败时返回 kInvalidSocket，错误码写进 *error。
NativeSocket openSocket(int family, int* error) {
#if defined(_WIN32)
    const NativeSocket s = ::WSASocketW(family, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                                        WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#else
    const NativeSocket s = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
#endif
    if (s == kInvalidSocket) {
        *error = lastSocketError();
        return kInvalidSocket;
    }
    const int prepare_error = prepareSocket(s);
    if (prepare_error != 0) {
        closeSocket(s);
        *error = prepare_error;
        return kInvalidSocket;
    }
    return s;
}

// 打开 TCP_NODELAY。失败不影响收发，只是小包可能被攒着发，所以不报错。
void setNoDelay(NativeSocket s) {
    const int one = 1;
    if (::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one),
                     sizeof(one)) != 0) {
        return;
    }
}

// "host:port"，IPv6 地址加方括号。
std::string joinHostPort(const std::string& host, std::uint16_t port) {
    if (host.find(':') != std::string::npos) return "[" + host + "]:" + std::to_string(port);
    return host + ":" + std::to_string(port);
}

std::string formatAddress(const sockaddr* addr, socklen_t length) {
    char host[NI_MAXHOST] = {};
    char service[NI_MAXSERV] = {};
    if (::getnameinfo(addr, length, host, static_cast<NameLength>(sizeof(host)), service,
                      static_cast<NameLength>(sizeof(service)),
                      NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
        return "?";
    }
    if (addr->sa_family == AF_INET6) return std::string("[") + host + "]:" + service;
    return std::string(host) + ":" + service;
}

// 截止时间，用来把一次调用里多次等待的时间加起来不超过 timeout_ms。
class Deadline {
public:
    explicit Deadline(int timeout_ms)
        : end_(std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)) {}

    // 剩余的毫秒数，向上取整；已经到时间返回 0。
    int remainingMs() const {
        const auto left =
            std::chrono::ceil<std::chrono::milliseconds>(end_ - std::chrono::steady_clock::now())
                .count();
        if (left <= 0) return 0;
        return left > INT_MAX ? INT_MAX : static_cast<int>(left);
    }

private:
    std::chrono::steady_clock::time_point end_;
};

enum class Readiness { kRead, kWrite };

// 等 socket 可读或可写，最多 timeout_ms 毫秒。返回 1 表示就绪，0 表示超时或被信号打断
// （调用方按剩余时间再等），-1 表示出错，错误码写进 *error。
int waitFor(NativeSocket s, Readiness what, int timeout_ms, int* error) {
#if defined(_WIN32)
    // 用 select 而不是 WSAPoll：较早的 Windows 10 上 WSAPoll 不报告异步 connect 失败。
    // 只放一个 socket，直接填 fd_set 的字段，不用 FD_SET 宏。
    fd_set ready_set;
    ready_set.fd_count = 1;
    ready_set.fd_array[0] = s;
    fd_set error_set;
    error_set.fd_count = 1;
    error_set.fd_array[0] = s;
    timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    const int r = ::select(0, what == Readiness::kRead ? &ready_set : nullptr,
                           what == Readiness::kWrite ? &ready_set : nullptr, &error_set, &tv);
#else
    pollfd entry{};
    entry.fd = s;
    entry.events = static_cast<short>(what == Readiness::kRead ? POLLIN : POLLOUT);
    const int r = ::poll(&entry, 1, timeout_ms);
#endif
    if (r > 0) return 1;
    if (r == 0) return 0;
    const int e = lastSocketError();
    if (isInterrupted(e)) return 0;
    *error = e;
    return -1;
}

Status invalidArgument(const char* where, const char* what) {
    return {StatusCode::kInvalidArgument, std::string(where) + ": " + what};
}

std::string timedOutAfter(int timeout_ms) {
    return "timed out after " + std::to_string(timeout_ms) + " ms";
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// TcpConnection

struct TcpConnection::Impl {
    NativeSocket sock = kInvalidSocket;
    std::string peer;
};

TcpConnection::TcpConnection() : impl_(std::make_unique<Impl>()) {}

TcpConnection::~TcpConnection() { close(); }

TcpConnection::TcpConnection(TcpConnection&& other) noexcept : impl_(std::move(other.impl_)) {}

TcpConnection& TcpConnection::operator=(TcpConnection&& other) noexcept {
    if (this != &other) {
        close();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

Status TcpConnection::connect(const std::string& host, std::uint16_t port, int timeout_ms) {
    static const char* const kWhere = "TcpConnection::connect";
    close();
    if (host.empty()) return invalidArgument(kWhere, "host is empty");
    if (port == 0) return invalidArgument(kWhere, "port must be 1..65535");
    if (timeout_ms <= 0) return invalidArgument(kWhere, "timeout_ms must be > 0");
    const Status ready = ensureSocketsReady();
    if (!ready.ok()) return ready;
    if (!impl_) impl_ = std::make_unique<Impl>();

    const std::string target = joinHostPort(host, port);
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_NUMERICSERV;
    addrinfo* list = nullptr;
    const std::string service = std::to_string(port);
    const int resolve_error = ::getaddrinfo(host.c_str(), service.c_str(), &hints, &list);
    if (resolve_error != 0 || list == nullptr) {
        return {StatusCode::kUnavailable,
                "cannot resolve " + target + ": " + describeResolveError(resolve_error)};
    }
    const std::unique_ptr<addrinfo, void (*)(addrinfo*)> list_guard(
        list, [](addrinfo* p) { ::freeaddrinfo(p); });

    const Deadline deadline(timeout_ms);
    std::string reason = "no usable address";
    for (const addrinfo* ai = list; ai != nullptr; ai = ai->ai_next) {
        int error = 0;
        const NativeSocket s = openSocket(ai->ai_family, &error);
        if (s == kInvalidSocket) {
            reason = describeSocketError(error);
            continue;
        }
        bool connected = ::connect(s, ai->ai_addr, static_cast<socklen_t>(ai->ai_addrlen)) == 0;
        if (!connected) {
            const int connect_error = lastSocketError();
            if (!isConnectInProgress(connect_error)) {
                reason = describeSocketError(connect_error);
                closeSocket(s);
                continue;
            }
            bool finished = false;
            while (!finished) {
                const int left = deadline.remainingMs();
                if (left == 0) {
                    closeSocket(s);
                    return {StatusCode::kUnavailable,
                            "cannot connect to " + target + ": " + timedOutAfter(timeout_ms)};
                }
                int wait_error = 0;
                const int w = waitFor(s, Readiness::kWrite, left, &wait_error);
                if (w < 0) {
                    reason = describeSocketError(wait_error);
                    finished = true;
                } else if (w > 0) {
                    int so_error = 0;
                    socklen_t length = sizeof(so_error);
                    if (::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error),
                                     &length) != 0) {
                        so_error = lastSocketError();
                    }
                    if (so_error == 0) {
                        connected = true;
                    } else {
                        reason = describeSocketError(so_error);
                    }
                    finished = true;
                }
            }
        }
        if (!connected) {
            closeSocket(s);
            continue;
        }
        setNoDelay(s);
        impl_->sock = s;
        impl_->peer = formatAddress(ai->ai_addr, static_cast<socklen_t>(ai->ai_addrlen));
        return Status::Ok();
    }
    return {StatusCode::kUnavailable, "cannot connect to " + target + ": " + reason};
}

Status TcpConnection::sendAll(const void* data, std::size_t size, int timeout_ms) {
    static const char* const kWhere = "TcpConnection::sendAll";
    if (timeout_ms <= 0) return invalidArgument(kWhere, "timeout_ms must be > 0");
    if (!isOpen()) return {StatusCode::kUnavailable, std::string(kWhere) + ": not connected"};
    if (size == 0) return Status::Ok();
    if (data == nullptr) return invalidArgument(kWhere, "data is null");

    auto fail = [this](const std::string& reason) {
        Status status(StatusCode::kUnavailable, "send to " + impl_->peer + " failed: " + reason);
        close();
        return status;
    };
    const char* bytes = static_cast<const char*>(data);
    const Deadline deadline(timeout_ms);
    std::size_t done = 0;
    while (done < size) {
        const std::size_t chunk = std::min(size - done, kMaxChunk);
#if defined(_WIN32)
        const int n = ::send(impl_->sock, bytes + done, static_cast<int>(chunk), 0);
#else
        const ssize_t n = ::send(impl_->sock, bytes + done, chunk, kSendFlags);
#endif
        if (n > 0) {
            done += static_cast<std::size_t>(n);
            continue;
        }
        const int e = lastSocketError();
        if (n < 0 && isInterrupted(e)) continue;
        if (n < 0 && isWouldBlock(e)) {
            const int left = deadline.remainingMs();
            if (left == 0) return fail(timedOutAfter(timeout_ms));
            int wait_error = 0;
            if (waitFor(impl_->sock, Readiness::kWrite, left, &wait_error) < 0) {
                return fail(describeSocketError(wait_error));
            }
            continue;
        }
        return fail(describeSocketError(e));
    }
    return Status::Ok();
}

Status TcpConnection::receiveExact(void* data, std::size_t size, int timeout_ms) {
    static const char* const kWhere = "TcpConnection::receiveExact";
    if (timeout_ms <= 0) return invalidArgument(kWhere, "timeout_ms must be > 0");
    if (!isOpen()) return {StatusCode::kUnavailable, std::string(kWhere) + ": not connected"};
    if (size == 0) return Status::Ok();
    if (data == nullptr) return invalidArgument(kWhere, "data is null");

    std::size_t done = 0;
    auto fail = [this, &done, size](const std::string& reason) {
        Status status(StatusCode::kUnavailable, "receive from " + impl_->peer + " failed after " +
                                                    std::to_string(done) + " of " +
                                                    std::to_string(size) + " bytes: " + reason);
        close();
        return status;
    };
    char* bytes = static_cast<char*>(data);
    const Deadline deadline(timeout_ms);
    while (done < size) {
        const std::size_t chunk = std::min(size - done, kMaxChunk);
#if defined(_WIN32)
        const int n = ::recv(impl_->sock, bytes + done, static_cast<int>(chunk), 0);
#else
        const ssize_t n = ::recv(impl_->sock, bytes + done, chunk, 0);
#endif
        if (n > 0) {
            done += static_cast<std::size_t>(n);
            continue;
        }
        if (n == 0) return fail("connection closed by peer");
        const int e = lastSocketError();
        if (isInterrupted(e)) continue;
        if (isWouldBlock(e)) {
            const int left = deadline.remainingMs();
            if (left == 0) return fail(timedOutAfter(timeout_ms));
            int wait_error = 0;
            if (waitFor(impl_->sock, Readiness::kRead, left, &wait_error) < 0) {
                return fail(describeSocketError(wait_error));
            }
            continue;
        }
        return fail(describeSocketError(e));
    }
    return Status::Ok();
}

void TcpConnection::close() {
    if (!impl_) return;
    if (impl_->sock != kInvalidSocket) {
        closeSocket(impl_->sock);
        impl_->sock = kInvalidSocket;
    }
    impl_->peer.clear();
}

bool TcpConnection::isOpen() const { return impl_ && impl_->sock != kInvalidSocket; }

std::string TcpConnection::peerAddress() const { return isOpen() ? impl_->peer : std::string(); }

// ---------------------------------------------------------------------------------------------
// TcpListener

struct TcpListener::Impl {
    NativeSocket sock = kInvalidSocket;
    std::uint16_t port = 0;
};

TcpListener::TcpListener() : impl_(std::make_unique<Impl>()) {}

TcpListener::~TcpListener() { close(); }

TcpListener::TcpListener(TcpListener&& other) noexcept : impl_(std::move(other.impl_)) {}

TcpListener& TcpListener::operator=(TcpListener&& other) noexcept {
    if (this != &other) {
        close();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

Status TcpListener::listen(const std::string& host, std::uint16_t port) {
    static const char* const kWhere = "TcpListener::listen";
    close();
    if (host.empty()) return invalidArgument(kWhere, "host is empty");
    const Status ready = ensureSocketsReady();
    if (!ready.ok()) return ready;
    if (!impl_) impl_ = std::make_unique<Impl>();

    const std::string target = joinHostPort(host, port);
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV | AI_PASSIVE;
    addrinfo* list = nullptr;
    const std::string service = std::to_string(port);
    if (::getaddrinfo(host.c_str(), service.c_str(), &hints, &list) != 0 || list == nullptr) {
        return {StatusCode::kInvalidArgument,
                std::string(kWhere) + ": '" + host + "' is not a numeric IP address"};
    }
    const std::unique_ptr<addrinfo, void (*)(addrinfo*)> list_guard(
        list, [](addrinfo* p) { ::freeaddrinfo(p); });

    auto fail = [&target](int error) {
        return Status(StatusCode::kUnavailable,
                      "cannot listen on " + target + ": " + describeSocketError(error));
    };
    int error = 0;
    const NativeSocket s = openSocket(list->ai_family, &error);
    if (s == kInvalidSocket) return fail(error);
    const int one = 1;
#if defined(_WIN32)
    // Windows 上的 SO_REUSEADDR 允许别的程序抢占同一端口，改用独占。
    const int reuse_option = SO_EXCLUSIVEADDRUSE;
#else
    // 程序重启后可以马上重新监听同一端口，不用等上一次连接的 TIME_WAIT 结束。
    const int reuse_option = SO_REUSEADDR;
#endif
    if (::setsockopt(s, SOL_SOCKET, reuse_option, reinterpret_cast<const char*>(&one),
                     sizeof(one)) != 0 ||
        ::bind(s, list->ai_addr, static_cast<socklen_t>(list->ai_addrlen)) != 0 ||
        ::listen(s, SOMAXCONN) != 0) {
        const int e = lastSocketError();
        closeSocket(s);
        return fail(e);
    }
    sockaddr_storage local{};
    socklen_t length = sizeof(local);
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&local), &length) != 0) {
        const int e = lastSocketError();
        closeSocket(s);
        return fail(e);
    }
    if (local.ss_family == AF_INET6) {
        impl_->port = ntohs(reinterpret_cast<const sockaddr_in6*>(&local)->sin6_port);
    } else {
        impl_->port = ntohs(reinterpret_cast<const sockaddr_in*>(&local)->sin_port);
    }
    impl_->sock = s;
    return Status::Ok();
}

std::uint16_t TcpListener::port() const { return isOpen() ? impl_->port : std::uint16_t{0}; }

Status TcpListener::accept(TcpConnection* out, int timeout_ms) {
    static const char* const kWhere = "TcpListener::accept";
    if (out == nullptr) return invalidArgument(kWhere, "out is null");
    if (timeout_ms <= 0) return invalidArgument(kWhere, "timeout_ms must be > 0");
    if (!isOpen()) return {StatusCode::kUnavailable, std::string(kWhere) + ": not listening"};

    const std::string where = "accept on port " + std::to_string(impl_->port);
    const Deadline deadline(timeout_ms);
    for (;;) {
        sockaddr_storage addr{};
        socklen_t length = sizeof(addr);
        const NativeSocket s = ::accept(impl_->sock, reinterpret_cast<sockaddr*>(&addr), &length);
        if (s != kInvalidSocket) {
            const int prepare_error = prepareSocket(s);
            if (prepare_error != 0) {
                closeSocket(s);
                return {StatusCode::kUnavailable,
                        where + " failed: " + describeSocketError(prepare_error)};
            }
            setNoDelay(s);
            out->close();
            if (!out->impl_) out->impl_ = std::make_unique<TcpConnection::Impl>();
            out->impl_->sock = s;
            out->impl_->peer = formatAddress(reinterpret_cast<const sockaddr*>(&addr), length);
            return Status::Ok();
        }
        const int e = lastSocketError();
        if (!isInterrupted(e) && !isWouldBlock(e) && !isTransientAcceptError(e)) {
            return {StatusCode::kUnavailable, where + " failed: " + describeSocketError(e)};
        }
        const int left = deadline.remainingMs();
        if (left == 0) return {StatusCode::kUnavailable, where + " " + timedOutAfter(timeout_ms)};
        int wait_error = 0;
        if (waitFor(impl_->sock, Readiness::kRead, left, &wait_error) < 0) {
            return {StatusCode::kUnavailable,
                    where + " failed: " + describeSocketError(wait_error)};
        }
    }
}

void TcpListener::close() {
    if (!impl_) return;
    if (impl_->sock != kInvalidSocket) {
        closeSocket(impl_->sock);
        impl_->sock = kInvalidSocket;
    }
    impl_->port = 0;
}

bool TcpListener::isOpen() const { return impl_ && impl_->sock != kInvalidSocket; }

}  // namespace oi
