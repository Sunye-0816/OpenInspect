// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 测试用的模拟 PLC（Modbus TCP 服务器），io.modbus_tcp 和 oi_station 收拍照信号的测试共用。
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

#include "oi/net.h"

namespace mock_plc {

inline std::uint16_t be16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

inline void putBe16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 8);
    p[1] = static_cast<std::uint8_t>(v & 0xFF);
}

inline constexpr std::uint8_t kFc03 = 0x03;
inline constexpr std::uint8_t kFc06 = 0x06;
inline constexpr std::uint8_t kFc16 = 0x10;

// 模拟 PLC：在 127.0.0.1 的随机端口上监听，后台线程一次服务一条连接，按协议应答 FC03、FC06、FC16，
// 记下寄存器和收到的请求。可以让下一个请求按指定方式出错。
class MockPlc {
public:
    enum class Fault {
        kNone,
        kException,           // 返回异常响应
        kWrongTransactionId,  // 应答的事务号加 1
        kWrongProtocol,       // 应答的协议号写成 1
        kWrongEcho,           // FC06 回显的值、FC16 应答的个数不对
        kNoReply,             // 收下请求但不应答
        kCloseWithoutReply,   // 收下请求后直接断开
        kCloseAfterReply,     // 应答后断开（像 PLC 因为空闲断开连接）
    };

    struct Request {
        std::uint8_t unit_id = 0;
        std::uint8_t function = 0;
        std::uint16_t address = 0;
        std::uint16_t count = 0;
    };

    // idle_timeout_ms：一条连接空闲这么久就断开，也是 stop() 等客户端断开的最长时间。
    explicit MockPlc(int idle_timeout_ms = 2000)
        : idle_timeout_ms_(idle_timeout_ms), registers_(65536, 0) {}
    ~MockPlc() { stop(); }
    MockPlc(const MockPlc&) = delete;
    MockPlc& operator=(const MockPlc&) = delete;

    bool start() {
        const oi::Status st = listener_.listen("127.0.0.1", 0);
        if (!st.ok()) {
            std::cerr << "mock PLC: " << st.message() << "\n";
            return false;
        }
        port_ = listener_.port();
        stop_ = false;
        thread_ = std::thread([this] { serve(); });
        return true;
    }

    void stop() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        listener_.close();
    }

    std::uint16_t port() const { return port_; }
    int connections() const { return connections_; }

    std::uint16_t reg(std::size_t address) {
        std::lock_guard<std::mutex> lock(mutex_);
        return registers_[address];
    }

    void setReg(std::size_t address, std::uint16_t value) {
        std::lock_guard<std::mutex> lock(mutex_);
        registers_[address] = value;
    }

    std::vector<Request> requests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return requests_;
    }

    int countRequests(std::uint8_t function) {
        int n = 0;
        for (const Request& r : requests()) n += r.function == function ? 1 : 0;
        return n;
    }

    // 下一个功能码为 function 的请求（0 表示任意请求）按 fault 出错，只生效一次。
    void injectFault(Fault fault, std::uint8_t function = 0, std::uint8_t exception_code = 2) {
        std::lock_guard<std::mutex> lock(mutex_);
        fault_ = fault;
        fault_function_ = function;
        exception_code_ = exception_code;
    }

private:
    void serve() {
        while (!stop_) {
            oi::TcpConnection conn;
            if (!listener_.accept(&conn, 50).ok()) continue;
            ++connections_;
            while (!stop_ && serveOne(conn)) {
            }
        }
    }

    // 收一个请求并应答。连接断开、出错或要断开时返回 false。
    bool serveOne(oi::TcpConnection& conn) {
        std::uint8_t header[7];
        if (!conn.receiveExact(header, sizeof header, idle_timeout_ms_).ok()) return false;
        const std::uint16_t transaction = be16(header);
        const std::uint16_t length = be16(header + 4);
        if (be16(header + 2) != 0 || length < 2 || length > 254) return false;
        std::uint8_t pdu[253];
        const std::size_t size = length - 1u;
        if (!conn.receiveExact(pdu, size, idle_timeout_ms_).ok()) return false;
        Request request;
        request.unit_id = header[6];
        request.function = pdu[0];
        if (size >= 5) {
            request.address = be16(pdu + 1);
            request.count = pdu[0] == kFc06 ? std::uint16_t{1} : be16(pdu + 3);
        }
        Fault fault = Fault::kNone;
        std::uint8_t exception_code = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            requests_.push_back(request);
            if (fault_ != Fault::kNone && (fault_function_ == 0 || fault_function_ == pdu[0])) {
                fault = fault_;
                exception_code = exception_code_;
                fault_ = Fault::kNone;
            }
        }
        if (fault == Fault::kCloseWithoutReply) return false;
        if (fault == Fault::kNoReply) return true;
        const std::vector<std::uint8_t> reply =
            fault == Fault::kException
                ? std::vector<std::uint8_t>{static_cast<std::uint8_t>(pdu[0] | 0x80),
                                            exception_code}
                : handle(pdu, size, fault == Fault::kWrongEcho);
        std::vector<std::uint8_t> frame(7 + reply.size());
        putBe16(frame.data(), fault == Fault::kWrongTransactionId
                                  ? static_cast<std::uint16_t>(transaction + 1)
                                  : transaction);
        putBe16(frame.data() + 2,
                static_cast<std::uint16_t>(fault == Fault::kWrongProtocol ? 1 : 0));
        putBe16(frame.data() + 4, static_cast<std::uint16_t>(reply.size() + 1));
        frame[6] = header[6];
        std::memcpy(frame.data() + 7, reply.data(), reply.size());
        if (!conn.sendAll(frame.data(), frame.size(), idle_timeout_ms_).ok()) return false;
        return fault != Fault::kCloseAfterReply;
    }

    // 按协议处理 FC03、FC06、FC16，返回应答 PDU；wrong_echo 时故意把应答写错。
    std::vector<std::uint8_t> handle(const std::uint8_t* pdu, std::size_t size, bool wrong_echo) {
        const std::uint8_t fc = pdu[0];
        const auto exception = [fc](std::uint8_t code) {
            return std::vector<std::uint8_t>{static_cast<std::uint8_t>(fc | 0x80), code};
        };
        if ((fc != kFc03 && fc != kFc06 && fc != kFc16) || size < 5) return exception(0x01);
        const std::uint16_t address = be16(pdu + 1);
        const std::uint16_t value_or_count = be16(pdu + 3);
        std::lock_guard<std::mutex> lock(mutex_);
        if (fc == kFc06) {
            if (size != 5) return exception(0x03);
            registers_[address] = value_or_count;
            std::vector<std::uint8_t> reply(pdu, pdu + 5);
            if (wrong_echo) reply[4] = static_cast<std::uint8_t>(reply[4] ^ 1);
            return reply;
        }
        const std::uint16_t count = value_or_count;
        if (fc == kFc03) {
            if (size != 5 || count < 1 || count > 125) return exception(0x03);
            if (address + count > 65536) return exception(0x02);
            std::vector<std::uint8_t> reply(2 + 2 * std::size_t{count});
            reply[0] = fc;
            reply[1] = static_cast<std::uint8_t>(2 * count);
            for (std::size_t i = 0; i < count; ++i) {
                putBe16(&reply[2 + 2 * i], registers_[address + i]);
            }
            return reply;
        }
        if (size < 6 || count < 1 || count > 123 || pdu[5] != 2 * count ||
            size != 6 + 2 * std::size_t{count}) {
            return exception(0x03);
        }
        if (address + count > 65536) return exception(0x02);
        for (std::size_t i = 0; i < count; ++i) registers_[address + i] = be16(pdu + 6 + 2 * i);
        std::vector<std::uint8_t> reply(pdu, pdu + 5);
        if (wrong_echo) putBe16(&reply[3], static_cast<std::uint16_t>(count + 1));
        return reply;
    }

    const int idle_timeout_ms_;
    oi::TcpListener listener_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<int> connections_{0};
    std::uint16_t port_ = 0;
    std::mutex mutex_;
    std::vector<std::uint16_t> registers_;
    std::vector<Request> requests_;
    Fault fault_ = Fault::kNone;
    std::uint8_t fault_function_ = 0;
    std::uint8_t exception_code_ = 2;
};

}  // namespace mock_plc
