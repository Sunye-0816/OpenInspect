// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Modbus TCP 输出插件 io.modbus_tcp：视觉做 Modbus TCP 客户端（主站），每次运行把总判定、各项测量值
// 和各项判定按固定布局写进 PLC 的保持寄存器，最后单独写序号。寄存器布局和 PLC 一侧的读法见
// docs/io-modbus-tcp.md。
//
// 协议按 Modbus 组织公开的 Modbus Application Protocol Specification V1.1b3 和 Modbus Messaging on
// TCP/IP Implementation Guide V1.0b（https://modbus.org/specs.php）自己实现，只用
// FC03（读保持寄存器）、 FC06（写单个寄存器）和 FC16（写多个寄存器）。网络收发用核心的 oi/net.h。
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "oi/net.h"
#include "oi/plugin_api.h"

namespace {

static_assert(std::numeric_limits<float>::is_iec559 && sizeof(float) == 4,
              "float32 values are written as IEEE 754 binary32");

// 寄存器区开头的 4 个寄存器：序号、总判定、测量项数、标志。
constexpr std::size_t kHeaderRegisters = 4;
// FC16 一次最多写 123 个寄存器（协议规定）。
constexpr std::size_t kMaxWriteCount = 123;
// MBAP 头 7 字节：事务号 2、协议号 2、长度 2、单元标识 1。PDU 最长 253 字节。
constexpr std::size_t kMbapSize = 7;
constexpr std::size_t kMaxPduSize = 253;

// 不常改的参数：界面的参数面板里默认收起。
oi::ParamDef advancedParam(oi::ParamDef def) {
    def.advanced = true;
    return def;
}

constexpr std::uint8_t kReadHoldingRegisters = 0x03;
constexpr std::uint8_t kWriteSingleRegister = 0x06;
constexpr std::uint8_t kWriteMultipleRegisters = 0x10;
constexpr std::uint8_t kExceptionFlag = 0x80;

// int32 模式下“没找到”（NaN）写的值。其它值最小只写到 -2147483647，免得和它混淆。
constexpr std::int32_t kInt32NotFound = std::numeric_limits<std::int32_t>::min();
constexpr double kInt32Limit = 2147483647.0;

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

enum class ValueType { kFloat32, kInt32 };
enum class WordOrder { kAbcd, kCdab };

// float32：NaN 照写 NaN（表示没找到）；超出 float 范围的写 ±inf（double 转 float
// 越界是未定义行为）。
std::uint32_t encodeFloat32(double v) {
    float f = 0.0f;
    if (std::isnan(v)) {
        f = std::numeric_limits<float>::quiet_NaN();
    } else if (v > static_cast<double>(std::numeric_limits<float>::max())) {
        f = std::numeric_limits<float>::infinity();
    } else if (v < -static_cast<double>(std::numeric_limits<float>::max())) {
        f = -std::numeric_limits<float>::infinity();
    } else {
        f = static_cast<float>(v);
    }
    std::uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof bits);
    return bits;
}

// int32：round(value × scale)，四舍五入（.5 远离 0）。NaN 写
// kInt32NotFound，超出范围的取最近的边界值。
std::uint32_t encodeInt32(double v, double scale) {
    const double scaled = v * scale;
    std::int32_t i = 0;
    if (std::isnan(scaled)) {
        i = kInt32NotFound;
    } else if (scaled >= kInt32Limit) {
        i = static_cast<std::int32_t>(kInt32Limit);
    } else if (scaled <= -kInt32Limit) {
        i = -static_cast<std::int32_t>(kInt32Limit);
    } else {
        i = static_cast<std::int32_t>(std::llround(scaled));
    }
    return static_cast<std::uint32_t>(i);
}

// 32 位数占两个寄存器：ABCD 高字在前（Modbus 惯例），CDAB 低字在前。寄存器内部总是高字节在前。
void putU32(std::uint16_t* regs, std::uint32_t v, WordOrder order) {
    const auto hi = static_cast<std::uint16_t>(v >> 16);
    const auto lo = static_cast<std::uint16_t>(v & 0xFFFF);
    regs[0] = order == WordOrder::kAbcd ? hi : lo;
    regs[1] = order == WordOrder::kAbcd ? lo : hi;
}

// 判定码：0 没有判定，1 OK，2 NG。
std::uint16_t verdictCode(oi::Verdict v) {
    if (v == oi::Verdict::kPass) return 1;
    if (v == oi::Verdict::kFail) return 2;
    return 0;
}

// Modbus TCP 客户端：一条连接，一问一答。任何错误都断开连接并返回 kUnavailable；
// 消息里写明请求（功能码、地址、个数）、PLC 地址和原因。
class ModbusClient {
public:
    void configure(std::string host, std::uint16_t port, std::uint8_t unit_id, int timeout_ms) {
        conn_.close();
        host_ = std::move(host);
        port_ = port;
        unit_id_ = unit_id;
        timeout_ms_ = timeout_ms;
    }

    bool isOpen() const { return conn_.isOpen(); }
    void close() { conn_.close(); }

    // 最近一次失败是不是 PLC 返回了异常响应：说明连接是好的，是请求本身被拒绝了。
    bool lastFailureWasException() const { return last_failure_was_exception_; }

    oi::Status connect() {
        last_failure_was_exception_ = false;
        const oi::Status st = conn_.connect(host_, port_, timeout_ms_);
        if (!st.ok()) return {st.code(), "io.modbus_tcp: " + st.message()};
        return st;
    }

    // FC03：读 count 个保持寄存器到 out。
    oi::Status readRegisters(std::uint16_t address, std::uint16_t count, std::uint16_t* out) {
        begin(kReadHoldingRegisters, address, count);
        std::uint8_t* pdu = request_.data() + kMbapSize;
        pdu[0] = kReadHoldingRegisters;
        putU16(pdu + 1, address);
        putU16(pdu + 3, count);
        std::size_t size = 0;
        oi::Status st = transact(5, &size);
        if (!st.ok()) return st;
        const std::uint8_t* rsp = response_.data() + kMbapSize;
        if (size != 2u + 2u * count || static_cast<unsigned>(rsp[1]) != 2u * count) {
            return invalidResponse("byte count " + std::to_string(rsp[1]) + ", expected " +
                                   std::to_string(2 * count));
        }
        for (std::size_t i = 0; i < count; ++i) out[i] = getU16(rsp + 2 + 2 * i);
        return oi::Status::Ok();
    }

    // FC06：写一个保持寄存器。PLC 应答原样回显请求。
    oi::Status writeRegister(std::uint16_t address, std::uint16_t value) {
        begin(kWriteSingleRegister, address, 1);
        std::uint8_t* pdu = request_.data() + kMbapSize;
        pdu[0] = kWriteSingleRegister;
        putU16(pdu + 1, address);
        putU16(pdu + 3, value);
        std::size_t size = 0;
        oi::Status st = transact(5, &size);
        if (!st.ok()) return st;
        if (size != 5 || std::memcmp(response_.data() + kMbapSize, pdu, 5) != 0) {
            return invalidResponse("the echo does not match the request");
        }
        return oi::Status::Ok();
    }

    // FC16：从 address 起写 count 个保持寄存器（1~123 个）。PLC 应答起始地址和个数。
    oi::Status writeRegisters(std::uint16_t address, const std::uint16_t* values,
                              std::size_t count) {
        begin(kWriteMultipleRegisters, address, count);
        std::uint8_t* pdu = request_.data() + kMbapSize;
        pdu[0] = kWriteMultipleRegisters;
        putU16(pdu + 1, address);
        putU16(pdu + 3, static_cast<std::uint16_t>(count));
        pdu[5] = static_cast<std::uint8_t>(2 * count);
        for (std::size_t i = 0; i < count; ++i) putU16(pdu + 6 + 2 * i, values[i]);
        std::size_t size = 0;
        oi::Status st = transact(6 + 2 * count, &size);
        if (!st.ok()) return st;
        const std::uint8_t* rsp = response_.data() + kMbapSize;
        if (size != 5 || getU16(rsp + 1) != address ||
            static_cast<std::size_t>(getU16(rsp + 3)) != count) {
            return invalidResponse("the address or quantity does not match the request");
        }
        return oi::Status::Ok();
    }

private:
    // 记下当前请求，出错时写进消息。
    void begin(std::uint8_t function, std::uint16_t address, std::size_t count) {
        function_ = function;
        address_ = address;
        count_ = count;
        last_failure_was_exception_ = false;
    }

    // 错误消息里的请求说明，例如 "FC16 write multiple registers (address 101, 15 registers)"。
    std::string describeRequest() const {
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
    oi::Status networkFailure(const oi::Status& st) {
        conn_.close();
        return {oi::StatusCode::kUnavailable,
                "io.modbus_tcp: " + describeRequest() + ": " + st.message()};
    }

    // PLC 答了，但应答不对（或者是异常响应）：先记下对端地址再断开。
    oi::Status plcFailure(const std::string& what) {
        const std::string peer = conn_.peerAddress();
        conn_.close();
        return {oi::StatusCode::kUnavailable,
                "io.modbus_tcp: " + describeRequest() + ": PLC " + peer + " " + what};
    }

    oi::Status invalidResponse(const std::string& detail) {
        return plcFailure("sent an invalid response: " + detail);
    }

    // 发出 request_ 里的 PDU（pdu_size 字节），收齐应答，检查 MBAP 头、事务号和功能码。
    // 成功时应答 PDU 在 response_[kMbapSize...]，长度写进 *response_size。
    // 发送和接收合计不超过 timeout_ms。应答里的单元标识不检查：有的 PLC 和网关会改写它。
    oi::Status transact(std::size_t pdu_size, std::size_t* response_size) {
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(timeout_ms_);
        ++transaction_id_;
        putU16(request_.data(), transaction_id_);
        putU16(request_.data() + 2, 0);
        putU16(request_.data() + 4, static_cast<std::uint16_t>(pdu_size + 1));
        request_[6] = unit_id_;
        oi::Status st = conn_.sendAll(request_.data(), kMbapSize + pdu_size, remainingMs(deadline));
        if (!st.ok()) return networkFailure(st);
        st = conn_.receiveExact(response_.data(), kMbapSize, remainingMs(deadline));
        if (!st.ok()) return networkFailure(st);
        const std::uint16_t transaction = getU16(response_.data());
        const std::uint16_t protocol = getU16(response_.data() + 2);
        const std::uint16_t length = getU16(response_.data() + 4);
        if (protocol != 0) {
            return invalidResponse("protocol identifier " + std::to_string(protocol) +
                                   ", expected 0");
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
        return oi::Status::Ok();
    }

    oi::TcpConnection conn_;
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

// 读取整数参数并检查范围。
oi::Status readIntParam(const oi::Params& params, const char* key, std::int64_t default_val,
                        std::int64_t min, std::int64_t max, std::int64_t* out) {
    auto it = params.find(key);
    if (it == params.end()) {
        *out = default_val;
        return oi::Status::Ok();
    }
    const auto* v = std::get_if<std::int64_t>(&it->second);
    if (v == nullptr || *v < min || *v > max) {
        return {oi::StatusCode::kInvalidArgument,
                std::string("parameter '") + key + "' must be an integer between " +
                    std::to_string(min) + " and " + std::to_string(max)};
    }
    *out = *v;
    return oi::Status::Ok();
}

oi::Status readStringParam(const oi::Params& params, const char* key,
                           const std::string& default_val, std::string* out) {
    auto it = params.find(key);
    if (it == params.end()) {
        *out = default_val;
        return oi::Status::Ok();
    }
    const auto* s = std::get_if<std::string>(&it->second);
    if (s == nullptr) {
        return {oi::StatusCode::kInvalidArgument,
                std::string("parameter '") + key + "' must be a string"};
    }
    *out = *s;
    return oi::Status::Ok();
}

// 读取数值参数（整数也接受）。
oi::Status readDoubleParam(const oi::Params& params, const char* key, double default_val,
                           double* out) {
    auto it = params.find(key);
    if (it == params.end()) {
        *out = default_val;
        return oi::Status::Ok();
    }
    if (const auto* d = std::get_if<double>(&it->second)) {
        *out = *d;
    } else if (const auto* i = std::get_if<std::int64_t>(&it->second)) {
        *out = static_cast<double>(*i);
    } else {
        return {oi::StatusCode::kInvalidArgument,
                std::string("parameter '") + key + "' must be a number"};
    }
    return oi::Status::Ok();
}

class ModbusTcpOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "io.modbus_tcp";
        i.label = "输出到 PLC（Modbus TCP）";
        i.side_effects = true;  // 写 PLC：界面上试跑流程时不运行
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary =
            "Write the measurements to PLC holding registers as a Modbus TCP client. Block at "
            "start_address: +0 sequence (1-65535, written last with FC06), +1 overall verdict "
            "(0 none, 1 OK, 2 NG if any measurement fails), +2 measurements written, +3 flags "
            "(bit0: more than max_count, the rest dropped), +4 values (2 registers each, float32 "
            "or int32 = round(value * scale), NaN as NaN or -2147483648), then +4+2*max_count "
            "one verdict per measurement (0 none, 1 pass, 2 fail); see docs/io-modbus-tcp.md. "
            "init() does not connect. run() connects when needed, reads the PLC's sequence with "
            "FC03 after connecting, writes the block with FC16, retries once on a connection "
            "left from an earlier run, and returns kUnavailable on errors";
        i.inputs = {{"measurements", "std::vector<Measurement>", "测量值"}};
        i.outputs = {{"sequence", "std::int64_t", "序号"}};
        const std::vector<oi::ParamChoice> value_type_choices = {
            {"float32", "32 位浮点数"}, {"int32", "32 位整数（乘以倍数后取整）"}};
        const std::vector<oi::ParamChoice> word_order_choices = {{"ABCD", "高位字在前（ABCD）"},
                                                                 {"CDAB", "低位字在前（CDAB）"}};
        // 第六项起是界面用的中文名、单位等，见 oi/operator.h 的 ParamDef。
        i.params = {
            {"host", "PLC IP address or host name (required)", std::string(), 0, 0, "PLC 地址"},
            {"port", "Modbus TCP port", std::int64_t{502}, 1, 65535, "端口"},
            advancedParam({"unit_id", "Unit identifier; most PLCs ignore it, gateways use it",
                           std::int64_t{1}, 0, 255, "从站号"}),
            {"start_address",
             "First holding register of the block, 0-based (register 40001 in PLC manuals is 0)",
             std::int64_t{0}, 0, 65535, "起始寄存器（从 0 起）"},
            {"max_count", "Measurement slots; the block is 4 + 3 * max_count registers",
             std::int64_t{16}, 1, 1000, "测量值个数"},
            {"value_type", "float32, or int32 = round(value * scale)", std::string("float32"), 0, 0,
             "数值格式", "", value_type_choices},
            {"scale", "Multiplier for int32 values (> 0)", 1000.0, 0, 0, "整数倍数"},
            {"word_order",
             "Register order of 32-bit values: ABCD = high word first, CDAB = low word first",
             std::string("ABCD"), 0, 0, "字序", "", word_order_choices},
            advancedParam({"timeout_ms", "Timeout for connecting and for each request",
                           std::int64_t{1000}, 1, 60000, "超时", "ms"}),
        };
        return i;
    }

    oi::Status init(const oi::Params& params) override {
        try {
            initialized_ = false;
            client_.close();
            std::string host, value_type, word_order;
            std::int64_t port = 0, unit_id = 0, start = 0, max_count = 0, timeout_ms = 0;
            double scale = 0.0;
            oi::Status st = readStringParam(params, "host", std::string(), &host);
            if (!st.ok()) return st;
            if (host.empty()) {
                return {oi::StatusCode::kInvalidArgument, "parameter 'host' is required"};
            }
            st = readIntParam(params, "port", 502, 1, 65535, &port);
            if (!st.ok()) return st;
            st = readIntParam(params, "unit_id", 1, 0, 255, &unit_id);
            if (!st.ok()) return st;
            st = readIntParam(params, "start_address", 0, 0, 65535, &start);
            if (!st.ok()) return st;
            st = readIntParam(params, "max_count", 16, 1, 1000, &max_count);
            if (!st.ok()) return st;
            st = readIntParam(params, "timeout_ms", 1000, 1, 60000, &timeout_ms);
            if (!st.ok()) return st;
            st = readStringParam(params, "value_type", "float32", &value_type);
            if (!st.ok()) return st;
            if (value_type != "float32" && value_type != "int32") {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'value_type' must be \"float32\" or \"int32\""};
            }
            st = readStringParam(params, "word_order", "ABCD", &word_order);
            if (!st.ok()) return st;
            if (word_order != "ABCD" && word_order != "CDAB") {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'word_order' must be \"ABCD\" or \"CDAB\""};
            }
            st = readDoubleParam(params, "scale", 1000.0, &scale);
            if (!st.ok()) return st;
            if (!std::isfinite(scale) || scale <= 0.0) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'scale' must be a finite number greater than 0"};
            }
            const std::int64_t block = static_cast<std::int64_t>(kHeaderRegisters) + 3 * max_count;
            if (start + block > 65536) {
                return {oi::StatusCode::kInvalidArgument,
                        "the register block (start_address " + std::to_string(start) + " + " +
                            std::to_string(block) + " registers for max_count " +
                            std::to_string(max_count) + ") must end at or below address 65535"};
            }
            client_.configure(host, static_cast<std::uint16_t>(port),
                              static_cast<std::uint8_t>(unit_id), static_cast<int>(timeout_ms));
            start_address_ = static_cast<std::uint16_t>(start);
            slots_ = static_cast<std::size_t>(max_count);
            value_type_ = value_type == "int32" ? ValueType::kInt32 : ValueType::kFloat32;
            word_order_ = word_order == "CDAB" ? WordOrder::kCdab : WordOrder::kAbcd;
            scale_ = scale;
            registers_.assign(static_cast<std::size_t>(block), 0);
            sequence_ = 0;
            initialized_ = true;
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, std::string("io.modbus_tcp init: ") + e.what()};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        try {
            if (!initialized_) {
                return {oi::StatusCode::kFailedPrecondition,
                        "io.modbus_tcp must be initialized before run"};
            }
            if (in.size() != 1 || out.size() != 1) {
                return {oi::StatusCode::kInvalidArgument,
                        "expects 1 input (measurements) and 1 output (sequence)"};
            }
            const auto* measurements = ctx.get<std::vector<oi::Measurement>>(in[0]);
            if (measurements == nullptr) {
                return {oi::StatusCode::kNotFound, "no measurements at " + in[0]};
            }
            fillRegisters(*measurements);
            // 连接是以前的 run() 留下的：PLC 可能因为空闲早把它断开了（不少 PLC 会这样），
            // 停线后的第一次写入就会失败。这种情况重连后再写一次，免得丢掉这一件的结果。
            // PLC 返回异常响应说明连接是好的、请求被拒绝了，重试没有用。
            const bool reused = client_.isOpen();
            oi::Status st = writeBlock();
            if (!st.ok() && reused && !client_.lastFailureWasException()) st = writeBlock();
            if (!st.ok()) return st;
            ctx.set(out[0], static_cast<std::int64_t>(sequence_));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            client_.close();
            return {oi::StatusCode::kInternal, std::string("io.modbus_tcp run: ") + e.what()};
        }
    }

private:
    // 按布局填好整个寄存器区（偏移 0 的序号在 writeBlock 里填）。
    void fillRegisters(const std::vector<oi::Measurement>& measurements) {
        std::fill(registers_.begin(), registers_.end(), std::uint16_t{0});
        bool any_pass = false;
        bool any_fail = false;
        for (const oi::Measurement& m : measurements) {
            if (m.verdict == oi::Verdict::kPass) any_pass = true;
            if (m.verdict == oi::Verdict::kFail) any_fail = true;
        }
        const std::size_t count = std::min(measurements.size(), slots_);
        registers_[1] = any_fail
                            ? verdictCode(oi::Verdict::kFail)
                            : verdictCode(any_pass ? oi::Verdict::kPass : oi::Verdict::kUnknown);
        registers_[2] = static_cast<std::uint16_t>(count);
        registers_[3] = static_cast<std::uint16_t>(measurements.size() > slots_ ? 1 : 0);
        for (std::size_t i = 0; i < count; ++i) {
            const oi::Measurement& m = measurements[i];
            const std::uint32_t bits = value_type_ == ValueType::kFloat32
                                           ? encodeFloat32(m.value)
                                           : encodeInt32(m.value, scale_);
            putU32(&registers_[kHeaderRegisters + 2 * i], bits, word_order_);
            registers_[kHeaderRegisters + 2 * slots_ + i] = verdictCode(m.verdict);
        }
    }

    // 没连上就先连，连上后读回 PLC 上的序号；然后写偏移 1 以后的全部内容，最后单独写新序号。
    // PLC 看到序号变了，数据一定已经写完整。
    oi::Status writeBlock() {
        if (!client_.isOpen()) {
            oi::Status st = client_.connect();
            if (!st.ok()) return st;
            std::uint16_t current = 0;
            st = client_.readRegisters(start_address_, 1, &current);
            if (!st.ok()) return st;
            sequence_ = current;
        }
        const auto next = static_cast<std::uint16_t>(sequence_ >= 65535 ? 1 : sequence_ + 1);
        registers_[0] = next;
        for (std::size_t offset = 1; offset < registers_.size(); offset += kMaxWriteCount) {
            const std::size_t n = std::min(kMaxWriteCount, registers_.size() - offset);
            const oi::Status st = client_.writeRegisters(
                static_cast<std::uint16_t>(start_address_ + offset), &registers_[offset], n);
            if (!st.ok()) return st;
        }
        const oi::Status st = client_.writeRegister(start_address_, next);
        if (!st.ok()) return st;
        sequence_ = next;
        return oi::Status::Ok();
    }

    ModbusClient client_;
    bool initialized_ = false;
    std::uint16_t start_address_ = 0;
    std::size_t slots_ = 16;
    ValueType value_type_ = ValueType::kFloat32;
    WordOrder word_order_ = WordOrder::kAbcd;
    double scale_ = 1000.0;
    // PLC 上当前的序号：连上时读回，每次写成功后更新。
    std::uint16_t sequence_ = 0;
    // 整个寄存器区，下标就是相对 start_address 的偏移。
    std::vector<std::uint16_t> registers_;
};

std::unique_ptr<oi::IOperator> create() { return std::make_unique<ModbusTcpOp>(); }

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    *out_status = registry->add(&create);
}
