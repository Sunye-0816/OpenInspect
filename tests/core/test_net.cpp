// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// TCP 封装（oi/net.h）的测试。全部走本机回环地址，不连外网。退出码 = 失败的检查数。
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "oi/net.h"

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

// 正常情况下用的超时。留足余量，CI 机器慢也不会误报；出错时测试最多多等这么久。
constexpr int kTimeoutMs = 5000;

double elapsedMs(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
}

// 在 127.0.0.1 上监听一个系统分配的端口。
bool listenLoopback(oi::TcpListener* listener) {
    const oi::Status st = listener->listen("127.0.0.1", 0);
    if (!st.ok()) std::cerr << "listen failed: " << st.message() << "\n";
    return st.ok();
}

// 1 MB 数据来回一趟，覆盖非阻塞 socket 上的分段发送和接收。
void testEchoLoopback() {
    oi::TcpListener listener;
    CHECK(!listener.isOpen());
    CHECK(listener.port() == 0);
    CHECK(listenLoopback(&listener));
    CHECK(listener.isOpen());
    const std::uint16_t port = listener.port();
    CHECK(port != 0);

    std::vector<unsigned char> payload(std::size_t{1} << 20);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<unsigned char>((i * 131u + 7u) & 0xFFu);
    }

    std::atomic<bool> server_ok{false};
    std::string server_peer;
    std::thread server([&] {
        oi::TcpConnection conn;
        if (!listener.accept(&conn, kTimeoutMs).ok()) return;
        server_peer = conn.peerAddress();
        std::vector<unsigned char> buffer(payload.size());
        if (!conn.receiveExact(buffer.data(), buffer.size(), kTimeoutMs).ok()) return;
        if (!conn.sendAll(buffer.data(), buffer.size(), kTimeoutMs).ok()) return;
        server_ok = true;
    });

    oi::TcpConnection client;
    CHECK(!client.isOpen());
    CHECK(client.peerAddress().empty());
    const oi::Status st = client.connect("127.0.0.1", port, kTimeoutMs);
    CHECK(st.ok());
    if (st.ok()) {
        CHECK(client.isOpen());
        CHECK(client.peerAddress() == "127.0.0.1:" + std::to_string(port));
        CHECK(client.sendAll(payload.data(), payload.size(), kTimeoutMs).ok());
        std::vector<unsigned char> echo(payload.size());
        CHECK(client.receiveExact(echo.data(), echo.size(), kTimeoutMs).ok());
        CHECK(echo == payload);
        // 0 字节直接成功；size 不为 0 时 data 不能为空。
        CHECK(client.sendAll(nullptr, 0, kTimeoutMs).ok());
        CHECK(client.receiveExact(nullptr, 0, kTimeoutMs).ok());
        CHECK(client.sendAll(nullptr, 4, kTimeoutMs).code() == oi::StatusCode::kInvalidArgument);
        CHECK(client.receiveExact(nullptr, 4, kTimeoutMs).code() ==
              oi::StatusCode::kInvalidArgument);
        CHECK(client.isOpen());
    }
    server.join();
    CHECK(server_ok);
    CHECK(contains(server_peer, "127.0.0.1:"));
}

// 对方不发数据：receiveExact 按时返回 kUnavailable，并关闭连接。
void testReceiveTimeout() {
    oi::TcpListener listener;
    if (!listenLoopback(&listener)) {
        CHECK(false);
        return;
    }
    // 服务器一直等着收，客户端超时关闭连接后它就会返回。
    std::thread server([&] {
        oi::TcpConnection conn;
        if (!listener.accept(&conn, kTimeoutMs).ok()) return;
        unsigned char byte = 0;
        (void)conn.receiveExact(&byte, 1, kTimeoutMs);
    });

    oi::TcpConnection client;
    CHECK(client.connect("127.0.0.1", listener.port(), kTimeoutMs).ok());
    unsigned char buffer[4] = {};
    const auto start = std::chrono::steady_clock::now();
    oi::Status st = client.receiveExact(buffer, sizeof(buffer), 200);
    const double ms = elapsedMs(start);
    std::cout << "receive timeout 200 ms took " << ms << " ms: " << st.message() << "\n";
    CHECK(st.code() == oi::StatusCode::kUnavailable);
    CHECK(contains(st.message(), "timed out after 200 ms"));
    CHECK(contains(st.message(), "127.0.0.1:"));
    CHECK(ms >= 190.0);
    CHECK(ms < 3000.0);
    CHECK(!client.isOpen());
    CHECK(client.peerAddress().empty());

    st = client.receiveExact(buffer, sizeof(buffer), 100);
    CHECK(st.code() == oi::StatusCode::kUnavailable);
    CHECK(contains(st.message(), "not connected"));
    server.join();
}

// 对方发了一半就关闭连接。
void testPeerClosedMidMessage() {
    oi::TcpListener listener;
    if (!listenLoopback(&listener)) {
        CHECK(false);
        return;
    }
    std::thread server([&] {
        oi::TcpConnection conn;
        if (!listener.accept(&conn, kTimeoutMs).ok()) return;
        const unsigned char part[3] = {1, 2, 3};
        (void)conn.sendAll(part, sizeof(part), kTimeoutMs);
        conn.close();
    });

    oi::TcpConnection client;
    CHECK(client.connect("127.0.0.1", listener.port(), kTimeoutMs).ok());
    unsigned char buffer[5] = {};
    const oi::Status st = client.receiveExact(buffer, sizeof(buffer), kTimeoutMs);
    std::cout << "peer closed: " << st.message() << "\n";
    CHECK(st.code() == oi::StatusCode::kUnavailable);
    CHECK(contains(st.message(), "connection closed by peer"));
    CHECK(contains(st.message(), "after 3 of 5 bytes"));
    CHECK(buffer[0] == 1 && buffer[1] == 2 && buffer[2] == 3);
    CHECK(!client.isOpen());
    server.join();
}

// 往对方已经关闭的连接写：进程不能被 SIGPIPE 杀掉，最终返回 kUnavailable。
void testSendToClosedPeer() {
    oi::TcpListener listener;
    if (!listenLoopback(&listener)) {
        CHECK(false);
        return;
    }
    std::thread server([&] {
        oi::TcpConnection conn;
        (void)listener.accept(&conn, kTimeoutMs);
    });  // conn 析构时关闭连接

    oi::TcpConnection client;
    CHECK(client.connect("127.0.0.1", listener.port(), kTimeoutMs).ok());
    server.join();

    const std::vector<unsigned char> block(64 * 1024, 0x5A);
    oi::Status st;
    for (int i = 0; i < 100 && st.ok(); ++i) {
        st = client.sendAll(block.data(), block.size(), 1000);
        if (st.ok()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::cout << "send to closed peer: " << st.message() << "\n";
    CHECK(st.code() == oi::StatusCode::kUnavailable);
    CHECK(contains(st.message(), "send to 127.0.0.1:"));
    CHECK(!client.isOpen());
}

// 端口上没有程序监听：返回 kUnavailable，消息里有地址。
// Windows 上连接本机未监听的端口要重试约 2 秒才报错，所以超时给 3 秒，报“拒绝”或“超时”都算对。
void testConnectionRefused() {
    oi::TcpListener listener;
    if (!listenLoopback(&listener)) {
        CHECK(false);
        return;
    }
    const std::uint16_t port = listener.port();
    listener.close();
    CHECK(!listener.isOpen());
    CHECK(listener.port() == 0);

    oi::TcpConnection client;
    const oi::Status st = client.connect("127.0.0.1", port, 3000);
    std::cout << "refused: " << st.message() << "\n";
    CHECK(st.code() == oi::StatusCode::kUnavailable);
    CHECK(contains(st.message(), "cannot connect to 127.0.0.1:" + std::to_string(port)));
    CHECK(!client.isOpen());
}

// 没有客户端时 accept 按时返回，监听不受影响，之后照常接受连接。
void testAcceptTimeout() {
    oi::TcpListener listener;
    if (!listenLoopback(&listener)) {
        CHECK(false);
        return;
    }
    oi::TcpConnection conn;
    const auto start = std::chrono::steady_clock::now();
    oi::Status st = listener.accept(&conn, 100);
    const double ms = elapsedMs(start);
    CHECK(st.code() == oi::StatusCode::kUnavailable);
    CHECK(contains(st.message(), "timed out after 100 ms"));
    CHECK(ms >= 90.0);
    CHECK(ms < 3000.0);
    CHECK(listener.isOpen());
    CHECK(!conn.isOpen());

    // 连接在内核里排队，不需要另开线程。
    oi::TcpConnection client;
    CHECK(client.connect("127.0.0.1", listener.port(), kTimeoutMs).ok());
    st = listener.accept(&conn, kTimeoutMs);
    CHECK(st.ok());
    CHECK(conn.isOpen());
    const unsigned char ping = 42;
    unsigned char got = 0;
    CHECK(client.sendAll(&ping, 1, kTimeoutMs).ok());
    CHECK(conn.receiveExact(&got, 1, kTimeoutMs).ok());
    CHECK(got == 42);
}

// connect 前自动断开旧连接；同一个对象可以反复连接。
void testReconnect() {
    oi::TcpListener listener;
    if (!listenLoopback(&listener)) {
        CHECK(false);
        return;
    }
    oi::TcpConnection client;
    oi::TcpConnection first;
    oi::TcpConnection second;
    CHECK(client.connect("127.0.0.1", listener.port(), kTimeoutMs).ok());
    CHECK(listener.accept(&first, kTimeoutMs).ok());
    CHECK(client.connect("127.0.0.1", listener.port(), kTimeoutMs).ok());
    CHECK(listener.accept(&second, kTimeoutMs).ok());

    unsigned char byte = 0;
    const oi::Status st = first.receiveExact(&byte, 1, kTimeoutMs);
    CHECK(st.code() == oi::StatusCode::kUnavailable);
    CHECK(contains(st.message(), "connection closed by peer"));

    const unsigned char value = 7;
    CHECK(client.sendAll(&value, 1, kTimeoutMs).ok());
    CHECK(second.receiveExact(&byte, 1, kTimeoutMs).ok());
    CHECK(byte == 7);
}

// 连接和监听都可以移动；移动后的旧对象不再持有连接，还能重新使用。
void testMove() {
    oi::TcpListener listener;
    if (!listenLoopback(&listener)) {
        CHECK(false);
        return;
    }
    const std::uint16_t port = listener.port();
    oi::TcpConnection client;
    oi::TcpConnection server_side;
    CHECK(client.connect("127.0.0.1", port, kTimeoutMs).ok());
    CHECK(listener.accept(&server_side, kTimeoutMs).ok());

    oi::TcpConnection moved(std::move(client));
    CHECK(moved.isOpen());
    CHECK(!client.isOpen());
    CHECK(client.peerAddress().empty());
    client.close();  // 对移动后的对象调用也安全

    oi::TcpConnection assigned;
    assigned = std::move(moved);
    CHECK(assigned.isOpen());
    CHECK(!moved.isOpen());
    const unsigned char value = 9;
    unsigned char byte = 0;
    CHECK(assigned.sendAll(&value, 1, kTimeoutMs).ok());
    CHECK(server_side.receiveExact(&byte, 1, kTimeoutMs).ok());
    CHECK(byte == 9);

    oi::TcpListener moved_listener(std::move(listener));
    CHECK(moved_listener.isOpen());
    CHECK(moved_listener.port() == port);
    CHECK(!listener.isOpen());
    CHECK(listener.port() == 0);

    // 移动后的旧连接对象重新连接，移动后的监听对象照常接受。
    CHECK(client.connect("127.0.0.1", port, kTimeoutMs).ok());
    oi::TcpConnection third;
    CHECK(moved_listener.accept(&third, kTimeoutMs).ok());
    CHECK(client.sendAll(&value, 1, kTimeoutMs).ok());
    CHECK(third.receiveExact(&byte, 1, kTimeoutMs).ok());

    // accept 的目标对象原来有连接时先关掉。
    oi::TcpConnection fourth_client;
    CHECK(fourth_client.connect("127.0.0.1", port, kTimeoutMs).ok());
    CHECK(moved_listener.accept(&third, kTimeoutMs).ok());
    const oi::Status st = client.receiveExact(&byte, 1, kTimeoutMs);
    CHECK(contains(st.message(), "connection closed by peer"));
}

// IPv6 回环。环境里没有 IPv6 时跳过。
void testIpv6Loopback() {
    oi::TcpListener listener;
    const oi::Status st = listener.listen("::1", 0);
    if (!st.ok()) {
        std::cout << "IPv6 loopback not available, skipped: " << st.message() << "\n";
        return;
    }
    oi::TcpConnection client;
    oi::TcpConnection server_side;
    CHECK(client.connect("::1", listener.port(), kTimeoutMs).ok());
    CHECK(client.peerAddress() == "[::1]:" + std::to_string(listener.port()));
    CHECK(listener.accept(&server_side, kTimeoutMs).ok());
    CHECK(contains(server_side.peerAddress(), "[::1]:"));
}

void testInvalidArguments() {
    oi::TcpConnection conn;
    CHECK(conn.connect("", 502, 100).code() == oi::StatusCode::kInvalidArgument);
    CHECK(conn.connect("127.0.0.1", 0, 100).code() == oi::StatusCode::kInvalidArgument);
    CHECK(conn.connect("127.0.0.1", 502, 0).code() == oi::StatusCode::kInvalidArgument);
    unsigned char buffer[4] = {};
    CHECK(conn.sendAll(buffer, 4, 0).code() == oi::StatusCode::kInvalidArgument);
    CHECK(conn.receiveExact(buffer, 4, -1).code() == oi::StatusCode::kInvalidArgument);
    const oi::Status not_connected = conn.sendAll(buffer, 4, 100);
    CHECK(not_connected.code() == oi::StatusCode::kUnavailable);
    CHECK(contains(not_connected.message(), "not connected"));
    CHECK(conn.receiveExact(buffer, 4, 100).code() == oi::StatusCode::kUnavailable);

    oi::TcpListener listener;
    CHECK(listener.listen("", 0).code() == oi::StatusCode::kInvalidArgument);
    // 监听只接受数字地址，不解析主机名。
    const oi::Status by_name = listener.listen("localhost", 0);
    CHECK(by_name.code() == oi::StatusCode::kInvalidArgument);
    CHECK(contains(by_name.message(), "not a numeric IP address"));
    CHECK(listener.listen("999.1.1.1", 0).code() == oi::StatusCode::kInvalidArgument);
    CHECK(!listener.isOpen());
    CHECK(listener.accept(nullptr, 100).code() == oi::StatusCode::kInvalidArgument);
    CHECK(listener.accept(&conn, 100).code() == oi::StatusCode::kUnavailable);
    CHECK(listenLoopback(&listener));
    CHECK(listener.accept(&conn, 0).code() == oi::StatusCode::kInvalidArgument);

    // 同一个端口不能被两个监听同时占用。
    oi::TcpListener second;
    const oi::Status in_use = second.listen("127.0.0.1", listener.port());
    CHECK(in_use.code() == oi::StatusCode::kUnavailable);
    CHECK(contains(in_use.message(), "cannot listen on 127.0.0.1:"));
}

}  // namespace

int main() {
    testEchoLoopback();
    testReceiveTimeout();
    testPeerClosedMidMessage();
    testSendToClosedPeer();
    testConnectionRefused();
    testAcceptTimeout();
    testReconnect();
    testMove();
    testIpv6Loopback();
    testInvalidArguments();
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
