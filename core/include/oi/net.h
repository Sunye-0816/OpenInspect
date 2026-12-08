// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 最小的阻塞式 TCP 封装，给需要联网的插件用（例如 io.modbus_tcp 写 PLC）。插件不直接调用系统的
// socket API：Windows（Winsock）和 macOS、Linux（POSIX socket）的差别都在 core/src/net.cpp 里。
// 本文件是契约文件（见 AGENTS.md 第 3 节）。
//
// 约定：
// - 所有调用都是阻塞的。带 timeout_ms 的调用最多等这么多毫秒（整个调用合计，不是每次系统调用），
//   timeout_ms 必须大于 0。
// - 参数不对返回 kInvalidArgument；连不上、超时、对方断开、网络出错都返回 kUnavailable，
//   消息里写明对端地址和原因（英文，带系统错误码）。不抛异常。
// - 收发出错（包括超时）后连接会被关闭：这时可能已经发出或收到了半条消息，继续用会读错位置。
// - 实例不是线程安全的：同一个实例同一时间只能由一个线程使用，不同实例可以在不同线程里用。
// - 实例可以移动，不能复制；析构时自动关闭。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "oi/status.h"

namespace oi {

// 一条 TCP 连接：用 connect() 连出去的，或者 TcpListener::accept() 接进来的。
class TcpConnection {
public:
    TcpConnection();
    ~TcpConnection();
    TcpConnection(TcpConnection&& other) noexcept;
    TcpConnection& operator=(TcpConnection&& other) noexcept;
    TcpConnection(const TcpConnection&) = delete;
    TcpConnection& operator=(const TcpConnection&) = delete;

    // 连接 host:port。host 是 IPv4 地址、IPv6 地址或主机名；主机名解析的时间不受 timeout_ms 限制，
    // 产线上建议直接写 IP 地址。解析出多个地址时依次尝试。已经连着时先断开。
    // 连上后打开 TCP_NODELAY（小包立即发出，不攒着）。
    Status connect(const std::string& host, std::uint16_t port, int timeout_ms);

    // 把 size 个字节全部发出去。size 为 0 时直接成功。
    Status sendAll(const void* data, std::size_t size, int timeout_ms);

    // 收满 size 个字节才返回。对方在收满之前关闭连接也返回 kUnavailable。size 为 0 时直接成功。
    Status receiveExact(void* data, std::size_t size, int timeout_ms);

    // 关闭连接；没有连接时什么也不做。
    void close();

    // 是否还持有连接。对方关闭连接要到下一次收发时才知道。
    bool isOpen() const;

    // 对端地址，例如 "192.168.0.10:502"、"[::1]:502"，用于日志和错误消息；没有连接时为空。
    std::string peerAddress() const;

private:
    friend class TcpListener;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 在本机的地址和端口上监听并接受连接。测试里的模拟设备用它，以后做服务器模式也用它。
class TcpListener {
public:
    TcpListener();
    ~TcpListener();
    TcpListener(TcpListener&& other) noexcept;
    TcpListener& operator=(TcpListener&& other) noexcept;
    TcpListener(const TcpListener&) = delete;
    TcpListener& operator=(const TcpListener&) = delete;

    // 在 host:port 上监听。host 是本机的 IP 地址（不解析主机名），例如 "127.0.0.1"、
    // "0.0.0.0"（所有 IPv4 网卡）、"::1"；port 为 0 时由系统分配一个空闲端口，用 port() 查。
    // 已经在监听时先关掉。
    Status listen(const std::string& host, std::uint16_t port);

    // 正在监听的端口；没有监听时为 0。
    std::uint16_t port() const;

    // 等一个连接进来，最多等 timeout_ms 毫秒。成功时 *out 原来的连接先关闭，再换成新连接
    // （同样打开 TCP_NODELAY）。超时返回 kUnavailable，监听不受影响，可以接着 accept。
    Status accept(TcpConnection* out, int timeout_ms);

    // 停止监听；没有监听时什么也不做。
    void close();

    bool isOpen() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace oi
