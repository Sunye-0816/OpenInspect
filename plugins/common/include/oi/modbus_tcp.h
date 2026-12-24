// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Modbus TCP 客户端（主站），读写 PLC 的保持寄存器。io.modbus_tcp 插件和 oi_station（从 PLC
// 收拍照信号） 共用。CMake 目标 oi::modbus_tcp。
//
// 协议按 Modbus 组织公开的 Modbus Application Protocol Specification V1.1b3 和 Modbus Messaging on
// TCP/IP Implementation Guide V1.0b（https://modbus.org/specs.php）自己实现，只用 FC03（读保持
// 寄存器）、FC06（写单个寄存器）和 FC16（写多个寄存器）。网络收发用核心的 oi/net.h。
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "oi/net.h"
#include "oi/status.h"

namespace oi {

// 一条连接，一问一答。任何错误都断开连接并返回 kUnavailable；消息里写明请求（功能码、地址、个数）、
// PLC 地址和原因。不是线程安全的。
class ModbusClient {
public:
    // 协议规定的一次最多读、写几个寄存器。
    static constexpr std::size_t kMaxReadCount = 125;
    static constexpr std::size_t kMaxWriteCount = 123;

    // prefix 加在每条错误消息前面，例如 "io.modbus_tcp: "。
    explicit ModbusClient(std::string prefix = {});

    // 换地址，断开现有的连接。
    void configure(std::string host, std::uint16_t port, std::uint8_t unit_id, int timeout_ms);

    bool isOpen() const { return conn_.isOpen(); }
    void close() { conn_.close(); }

    // 最近一次失败是不是 PLC 返回了异常响应：说明连接是好的，是请求本身被拒绝了。
    bool lastFailureWasException() const { return last_failure_was_exception_; }

    Status connect();
    // FC03：读 count 个保持寄存器（1~125 个）到 out。
    Status readRegisters(std::uint16_t address, std::uint16_t count, std::uint16_t* out);
    // FC06：写一个保持寄存器。
    Status writeRegister(std::uint16_t address, std::uint16_t value);
    // FC16：从 address 起写 count 个保持寄存器（1~123 个）。
    Status writeRegisters(std::uint16_t address, const std::uint16_t* values, std::size_t count);

private:
    // MBAP 头 7 字节：事务号 2、协议号 2、长度 2、单元标识 1。PDU 最长 253 字节。
    static constexpr std::size_t kMbapSize = 7;
    static constexpr std::size_t kMaxPduSize = 253;

    void begin(std::uint8_t function, std::uint16_t address, std::size_t count);
    std::string describeRequest() const;
    Status networkFailure(const Status& st);
    Status plcFailure(const std::string& what);
    Status invalidResponse(const std::string& detail);
    Status transact(std::size_t pdu_size, std::size_t* response_size);

    const std::string prefix_;
    TcpConnection conn_;
    std::string host_;
    std::uint16_t port_ = 502;
    std::uint8_t unit_id_ = 1;
    int timeout_ms_ = 1000;
    std::uint16_t transaction_id_ = 0;
    bool last_failure_was_exception_ = false;
    std::uint8_t function_ = 0;
    std::uint16_t address_ = 0;
    std::size_t count_ = 0;
    std::array<std::uint8_t, kMbapSize + kMaxPduSize> request_{};
    std::array<std::uint8_t, kMbapSize + kMaxPduSize> response_{};
};

}  // namespace oi
