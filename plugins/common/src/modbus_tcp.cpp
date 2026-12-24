// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/modbus_tcp.h"

#include <chrono>
#include <cstring>
#include <utility>

namespace oi {
namespace {

constexpr std::uint8_t kReadHoldingRegisters = 0x03;
constexpr std::uint8_t kWriteSingleRegister = 0x06;
constexpr std::uint8_t kWriteMultipleRegisters = 0x10;
constexpr std::uint8_t kExceptionFlag = 0x80;

using Clock = std::chrono::steady_clock;

struct ExceptionName {
    std::uint8_t code;
    const char* name;
};

// 协议规定的异常码。
constexpr ExceptionName kExceptionNames[] = {
    {0x01, "illegal function"},
    {0x02, "illegal data address"},
    {0x03, "illegal data value"},
    {0x04, "server device failure"},
    {0x05, "acknowledge"},
    {0x06, "server device busy"},
    {0x08, "memory parity error"},
    {0x0A, "gateway path unavailable"},
    {0x0B, "gateway target device failed to respond"},
};

const char* exceptionName(std::uint8_t code) {
    for (const ExceptionName& e : kExceptionNames) {
        if (e.code == code) return e.name;
    }
    return "unknown exception";
}

// Modbus 的 16 位字段都是高字节在前。
void putU16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 8);
    p[1] = static_cast<std::uint8_t>(v & 0xFF);
}

std::uint16_t getU16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

// 离截止时间还剩多少毫秒，至少 1（oi/net.h 要求超时大于 0；已经到点时只再等 1 毫秒）。
int remainingMs(Clock::time_point deadline) {
    const long long left = static_cast<long long>(
        std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count());
    return left < 1 ? 1 : static_cast<int>(left);
}

}  // namespace

ModbusClient::ModbusClient(std::string prefix) : prefix_(std::move(prefix)) {}

void ModbusClient::configure(std::string host, std::uint16_t port, std::uint8_t unit_id,
                             int timeout_ms) {
    conn_.close();
    host_ = std::move(host);
    port_ = port;
    unit_id_ = unit_id;
    timeout_ms_ = timeout_ms;
}

Status ModbusClient::connect() {
    last_failure_was_exception_ = false;
    const Status st = conn_.connect(host_, port_, timeout_ms_);
    if (!st.ok()) return {st.code(), prefix_ + st.message()};
    return st;
}

Status ModbusClient::readRegisters(std::uint16_t address, std::uint16_t count, std::uint16_t* out) {
    begin(kReadHoldingRegisters, address, count);
    std::uint8_t* pdu = request_.data() + kMbapSize;
    pdu[0] = kReadHoldingRegisters;
    putU16(pdu + 1, address);
    putU16(pdu + 3, count);
    std::size_t size = 0;
    Status st = transact(5, &size);
    if (!st.ok()) return st;
    const std::uint8_t* rsp = response_.data() + kMbapSize;
    if (size != 2u + 2u * count || static_cast<unsigned>(rsp[1]) != 2u * count) {
        return invalidResponse("byte count " + std::to_string(rsp[1]) + ", expected " +
                               std::to_string(2 * count));
    }
    for (std::size_t i = 0; i < count; ++i) out[i] = getU16(rsp + 2 + 2 * i);
    return Status::Ok();
}

// PLC 应答原样回显请求。
Status ModbusClient::writeRegister(std::uint16_t address, std::uint16_t value) {
    begin(kWriteSingleRegister, address, 1);
    std::uint8_t* pdu = request_.data() + kMbapSize;
    pdu[0] = kWriteSingleRegister;
    putU16(pdu + 1, address);
    putU16(pdu + 3, value);
    std::size_t size = 0;
    Status st = transact(5, &size);
    if (!st.ok()) return st;
    if (size != 5 || std::memcmp(response_.data() + kMbapSize, pdu, 5) != 0) {
        return invalidResponse("the echo does not match the request");
    }
    return Status::Ok();
}

// PLC 应答起始地址和个数。
Status ModbusClient::writeRegisters(std::uint16_t address, const std::uint16_t* values,
                                    std::size_t count) {
    begin(kWriteMultipleRegisters, address, count);
    std::uint8_t* pdu = request_.data() + kMbapSize;
    pdu[0] = kWriteMultipleRegisters;
    putU16(pdu + 1, address);
    putU16(pdu + 3, static_cast<std::uint16_t>(count));
    pdu[5] = static_cast<std::uint8_t>(2 * count);
    for (std::size_t i = 0; i < count; ++i) putU16(pdu + 6 + 2 * i, values[i]);
    std::size_t size = 0;
    Status st = transact(6 + 2 * count, &size);
    if (!st.ok()) return st;
    const std::uint8_t* rsp = response_.data() + kMbapSize;
    if (size != 5 || getU16(rsp + 1) != address ||
        static_cast<std::size_t>(getU16(rsp + 3)) != count) {
        return invalidResponse("the address or quantity does not match the request");
    }
    return Status::Ok();
}

// 记下当前请求，出错时写进消息。
void ModbusClient::begin(std::uint8_t function, std::uint16_t address, std::size_t count) {
    function_ = function;
    address_ = address;
    count_ = count;
    last_failure_was_exception_ = false;
}

// 错误消息里的请求说明，例如 "FC16 write multiple registers (address 101, 15 registers)"。
std::string ModbusClient::describeRequest() const {
    std::string s;
    if (function_ == kReadHoldingRegisters) {
        s = "FC03 read holding registers (address ";
    } else if (function_ == kWriteSingleRegister) {
        s = "FC06 write single register (address ";
    } else {
        s = "FC16 write multiple registers (address ";
    }
    s += std::to_string(address_);
    if (function_ != kWriteSingleRegister) {
        s += ", " + std::to_string(count_) + (count_ == 1 ? " register" : " registers");
    }
    return s + ")";
}

// 网络出错：oi/net.h 已经关闭了连接，它的消息里有 PLC 地址和原因。
Status ModbusClient::networkFailure(const Status& st) {
    conn_.close();
    return {StatusCode::kUnavailable, prefix_ + describeRequest() + ": " + st.message()};
}

// PLC 答了，但应答不对（或者是异常响应）：先记下对端地址再断开。
Status ModbusClient::plcFailure(const std::string& what) {
    const std::string peer = conn_.peerAddress();
    conn_.close();
    return {StatusCode::kUnavailable, prefix_ + describeRequest() + ": PLC " + peer + " " + what};
}

Status ModbusClient::invalidResponse(const std::string& detail) {
    return plcFailure("sent an invalid response: " + detail);
}

// 发出 request_ 里的 PDU（pdu_size 字节），收齐应答，检查 MBAP 头、事务号和功能码。
// 成功时应答 PDU 在 response_[kMbapSize...]，长度写进 *response_size。
// 发送和接收合计不超过 timeout_ms。应答里的单元标识不检查：有的 PLC 和网关会改写它。
Status ModbusClient::transact(std::size_t pdu_size, std::size_t* response_size) {
    const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(timeout_ms_);
    ++transaction_id_;
    putU16(request_.data(), transaction_id_);
    putU16(request_.data() + 2, 0);
    putU16(request_.data() + 4, static_cast<std::uint16_t>(pdu_size + 1));
    request_[6] = unit_id_;
    Status st = conn_.sendAll(request_.data(), kMbapSize + pdu_size, remainingMs(deadline));
    if (!st.ok()) return networkFailure(st);
    st = conn_.receiveExact(response_.data(), kMbapSize, remainingMs(deadline));
    if (!st.ok()) return networkFailure(st);
    const std::uint16_t transaction = getU16(response_.data());
    const std::uint16_t protocol = getU16(response_.data() + 2);
    const std::uint16_t length = getU16(response_.data() + 4);
    if (protocol != 0) {
        return invalidResponse("protocol identifier " + std::to_string(protocol) + ", expected 0");
    }
    if (length < 2 || static_cast<std::size_t>(length) > kMaxPduSize + 1) {
        return invalidResponse("length field " + std::to_string(length));
    }
    const std::size_t size = length - 1u;
    st = conn_.receiveExact(response_.data() + kMbapSize, size, remainingMs(deadline));
    if (!st.ok()) return networkFailure(st);
    if (transaction != transaction_id_) {
        return invalidResponse("transaction id " + std::to_string(transaction) + ", expected " +
                               std::to_string(transaction_id_));
    }
    const std::uint8_t* rsp = response_.data() + kMbapSize;
    if (rsp[0] == (function_ | kExceptionFlag) && size == 2) {
        last_failure_was_exception_ = true;
        return plcFailure("returned exception " + std::to_string(rsp[1]) + " (" +
                          exceptionName(rsp[1]) + ")");
    }
    if (rsp[0] != function_) {
        return invalidResponse("function code " + std::to_string(rsp[0]) + " in a " +
                               std::to_string(size) + "-byte response");
    }
    *response_size = size;
    return Status::Ok();
}

}  // namespace oi
