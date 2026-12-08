// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// io.modbus_tcp 插件的测试。测试里起一个模拟 PLC（TcpListener 加一个线程，按协议应答
// FC03、FC06、FC16
// 并记下寄存器），检查寄存器布局、两种字序、两种数值类型、序号接续和循环、测量项多于 max_count、
// 分段写入、异常响应和错误的应答、超时、PLC 断开后的重连和重试、PLC 没开，
// 以及用流程文件把 example.threshold_count 接到 io.modbus_tcp。退出码 = 失败的检查数。
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "oi/flow.h"
#include "oi/net.h"
#include "oi/plugin_loader.h"

namespace fs = std::filesystem;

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

std::uint16_t be16(const std::uint8_t* p) { return static_cast<std::uint16_t>((p[0] << 8) | p[1]); }

void putBe16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 8);
    p[1] = static_cast<std::uint8_t>(v & 0xFF);
}

constexpr std::uint8_t kFc03 = 0x03;
constexpr std::uint8_t kFc06 = 0x06;
constexpr std::uint8_t kFc16 = 0x10;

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

oi::Measurement measurement(double value, oi::Verdict verdict) {
    oi::Measurement m;
    m.name = "m";
    m.value = value;
    m.unit = "mm";
    m.verdict = verdict;
    return m;
}

// 按字序把两个寄存器拼回 32 位数。
std::uint32_t joinWords(std::uint16_t first, std::uint16_t second, bool high_word_first) {
    return high_word_first ? (std::uint32_t{first} << 16) | second
                           : (std::uint32_t{second} << 16) | first;
}

float asFloat(std::uint32_t bits) {
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof f);
    return f;
}

std::uint32_t floatBits(float f) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof bits);
    return bits;
}

oi::Params plcParams(std::uint16_t port) {
    oi::Params p;
    p["host"] = std::string("127.0.0.1");
    p["port"] = std::int64_t{port};
    p["timeout_ms"] = std::int64_t{2000};
    return p;
}

std::unique_ptr<oi::IOperator> makeOp(const oi::Registry& reg, const oi::Params& params) {
    std::unique_ptr<oi::IOperator> op = reg.create("io.modbus_tcp");
    if (!op) {
        std::cerr << "io.modbus_tcp is not registered\n";
        return nullptr;
    }
    const oi::Status st = op->init(params);
    if (!st.ok()) {
        std::cerr << "init failed: " << st.message() << "\n";
        return nullptr;
    }
    return op;
}

struct RunResult {
    oi::Status status;
    std::int64_t sequence = -1;
};

RunResult runOnce(oi::IOperator& op, const std::vector<oi::Measurement>& measurements) {
    oi::Context ctx;
    ctx.set("judge.measurements", measurements);
    RunResult r;
    r.status = op.run(ctx, {"judge.measurements"}, {"plc.sequence"});
    if (r.status.ok()) {
        const auto* sequence = ctx.get<std::int64_t>("plc.sequence");
        r.sequence = sequence != nullptr ? *sequence : -2;
    } else {
        std::cout << "  run error (may be expected): " << r.status.message() << "\n";
    }
    return r;
}

void testInfoAndInit(const oi::Registry& reg) {
    std::unique_ptr<oi::IOperator> op = reg.create("io.modbus_tcp");
    CHECK(op != nullptr);
    if (!op) return;
    const oi::OperatorInfo info = op->info();
    CHECK(info.license == "Apache-2.0");
    CHECK(info.inputs.size() == 1 && info.inputs[0].name == "measurements" &&
          info.inputs[0].type == "std::vector<Measurement>");
    CHECK(info.outputs.size() == 1 && info.outputs[0].name == "sequence" &&
          info.outputs[0].type == "std::int64_t");

    // 没初始化就运行。
    oi::Context ctx;
    ctx.set("judge.measurements", std::vector<oi::Measurement>{});
    CHECK(op->run(ctx, {"judge.measurements"}, {"plc.sequence"}).code() ==
          oi::StatusCode::kFailedPrecondition);

    const auto expectInvalid = [&](const oi::Params& params, const std::string& sub) {
        const oi::Status st = op->init(params);
        const bool ok =
            st.code() == oi::StatusCode::kInvalidArgument && contains(st.message(), sub);
        if (!ok) std::cerr << "  init message: " << st.message() << "\n";
        CHECK(ok);
    };
    oi::Params base;
    base["host"] = std::string("192.0.2.1");  // TEST-NET-1，不会真的连
    expectInvalid({}, "host");
    expectInvalid({{"host", std::string()}}, "host");
    expectInvalid({{"host", std::int64_t{1}}}, "host");
    const auto with = [&](const char* key, oi::ParamValue value) {
        oi::Params p = base;
        p[key] = std::move(value);
        return p;
    };
    expectInvalid(with("port", std::int64_t{0}), "port");
    expectInvalid(with("port", std::int64_t{65536}), "port");
    expectInvalid(with("port", std::string("502")), "port");
    expectInvalid(with("unit_id", std::int64_t{256}), "unit_id");
    expectInvalid(with("start_address", std::int64_t{-1}), "start_address");
    expectInvalid(with("max_count", std::int64_t{0}), "max_count");
    expectInvalid(with("max_count", std::int64_t{1001}), "max_count");
    expectInvalid(with("value_type", std::string("float64")), "value_type");
    expectInvalid(with("word_order", std::string("BADC")), "word_order");
    expectInvalid(with("scale", 0.0), "scale");
    expectInvalid(with("scale", -1.0), "scale");
    expectInvalid(with("scale", std::numeric_limits<double>::quiet_NaN()), "scale");
    expectInvalid(with("scale", std::string("x")), "scale");
    expectInvalid(with("timeout_ms", std::int64_t{0}), "timeout_ms");
    // 寄存器区超出 65535：16 个槽位要 4 + 48 = 52 个寄存器。
    oi::Params too_high = with("start_address", std::int64_t{65485});
    expectInvalid(too_high, "65535");
    CHECK(op->init(with("start_address", std::int64_t{65484})).ok());

    // init() 不连 PLC：地址连不上也能初始化成功，整数的 scale 也接受。
    oi::Params valid = with("scale", std::int64_t{100});
    valid["value_type"] = std::string("int32");
    CHECK(op->init(valid).ok());
    // 输入不在、端口个数不对：在连 PLC 之前就返回。
    oi::Context empty;
    CHECK(op->run(empty, {"judge.measurements"}, {"plc.sequence"}).code() ==
          oi::StatusCode::kNotFound);
    CHECK(op->run(ctx, {}, {"plc.sequence"}).code() == oi::StatusCode::kInvalidArgument);
}

// float32、ABCD：寄存器布局、单元标识、写入顺序，不越过寄存器区的边界。
void testFloat32Layout(const oi::Registry& reg) {
    MockPlc plc;
    CHECK(plc.start());
    plc.setReg(99, 0x1234);
    plc.setReg(116, 0xABCD);
    oi::Params params = plcParams(plc.port());
    params["start_address"] = std::int64_t{100};
    params["max_count"] = std::int64_t{4};
    params["unit_id"] = std::int64_t{7};
    std::unique_ptr<oi::IOperator> op = makeOp(reg, params);
    CHECK(op != nullptr);
    if (!op) return;
    const RunResult r = runOnce(
        *op, {measurement(12.5, oi::Verdict::kPass), measurement(-0.75, oi::Verdict::kFail),
              measurement(std::numeric_limits<double>::quiet_NaN(), oi::Verdict::kUnknown)});
    CHECK(r.status.ok());
    CHECK(r.sequence == 1);
    CHECK(plc.reg(100) == 1);                                 // 序号
    CHECK(plc.reg(101) == 2);                                 // 有一项 NG
    CHECK(plc.reg(102) == 3);                                 // 项数
    CHECK(plc.reg(103) == 0);                                 // 标志
    CHECK(plc.reg(104) == 0x4148 && plc.reg(105) == 0x0000);  // 12.5f = 0x41480000
    CHECK(plc.reg(106) == 0xBF40 && plc.reg(107) == 0x0000);  // -0.75f = 0xBF400000
    CHECK(std::isnan(asFloat(joinWords(plc.reg(108), plc.reg(109), true))));
    CHECK(plc.reg(110) == 0 && plc.reg(111) == 0);  // 没用到的槽位
    CHECK(plc.reg(112) == 1 && plc.reg(113) == 2 && plc.reg(114) == 0 && plc.reg(115) == 0);
    CHECK(plc.reg(99) == 0x1234 && plc.reg(116) == 0xABCD);

    const std::vector<MockPlc::Request> reqs = plc.requests();
    CHECK(reqs.size() == 3);
    if (reqs.size() == 3) {
        CHECK(reqs[0].function == kFc03 && reqs[0].address == 100 && reqs[0].count == 1);
        CHECK(reqs[1].function == kFc16 && reqs[1].address == 101 && reqs[1].count == 15);
        CHECK(reqs[2].function == kFc06 && reqs[2].address == 100);
        for (const MockPlc::Request& q : reqs) CHECK(q.unit_id == 7);
    }
}

// int32、CDAB：缩放、四舍五入（.5 远离 0）、超出范围取边界、NaN 写 INT32_MIN。
void testInt32Cdab(const oi::Registry& reg) {
    MockPlc plc;
    CHECK(plc.start());
    oi::Params params = plcParams(plc.port());
    params["value_type"] = std::string("int32");
    params["word_order"] = std::string("CDAB");
    params["max_count"] = std::int64_t{6};
    std::unique_ptr<oi::IOperator> op = makeOp(reg, params);
    CHECK(op != nullptr);
    if (!op) return;
    const RunResult r = runOnce(
        *op, {measurement(12.5, oi::Verdict::kPass), measurement(-0.0625, oi::Verdict::kPass),
              measurement(3e9, oi::Verdict::kPass), measurement(-3e9, oi::Verdict::kPass),
              measurement(std::numeric_limits<double>::quiet_NaN(), oi::Verdict::kPass),
              measurement(0.0625, oi::Verdict::kPass)});
    CHECK(r.status.ok());
    CHECK(plc.reg(1) == 1);  // 全部 OK
    CHECK(plc.reg(2) == 6);
    const std::int32_t expected[6] = {
        12500, -63, 2147483647, -2147483647, std::numeric_limits<std::int32_t>::min(), 63};
    for (std::size_t i = 0; i < 6; ++i) {
        const std::uint16_t first = plc.reg(4 + 2 * i);
        const std::uint16_t second = plc.reg(5 + 2 * i);
        const auto value = static_cast<std::int32_t>(joinWords(first, second, false));
        if (value != expected[i]) std::cerr << "  slot " << i << ": " << value << "\n";
        CHECK(value == expected[i]);
    }
    // CDAB 低字在前：12500 = 0x000030D4。
    CHECK(plc.reg(4) == 0x30D4 && plc.reg(5) == 0x0000);
}

// 序号从 PLC 上的值接着写，65535 之后回到 1；连接一直开着时只在连上时读一次。
// 程序重启（新的算子实例）后从 PLC 上读回的值接着写。总判定：没有测量项或只有未判定项时为 0。
void testSequence(const oi::Registry& reg) {
    MockPlc plc;
    CHECK(plc.start());
    plc.setReg(0, 65534);
    oi::Params params = plcParams(plc.port());
    params["max_count"] = std::int64_t{2};
    params["word_order"] = std::string("CDAB");
    {
        std::unique_ptr<oi::IOperator> op = makeOp(reg, params);
        CHECK(op != nullptr);
        if (!op) return;
        RunResult r = runOnce(*op, {});
        CHECK(r.status.ok() && r.sequence == 65535);
        CHECK(plc.reg(0) == 65535 && plc.reg(1) == 0 && plc.reg(2) == 0);
        r = runOnce(*op, {measurement(1.0, oi::Verdict::kUnknown)});
        CHECK(r.status.ok() && r.sequence == 1);
        CHECK(plc.reg(0) == 1 && plc.reg(1) == 0 && plc.reg(2) == 1);
        CHECK(asFloat(joinWords(plc.reg(4), plc.reg(5), false)) == 1.0f);
        r = runOnce(*op, {measurement(2.0, oi::Verdict::kPass)});
        CHECK(r.status.ok() && r.sequence == 2);
        CHECK(plc.reg(1) == 1);
        CHECK(plc.countRequests(kFc03) == 1);
        CHECK(plc.connections() == 1);
    }
    std::unique_ptr<oi::IOperator> restarted = makeOp(reg, params);
    CHECK(restarted != nullptr);
    if (!restarted) return;
    const RunResult r = runOnce(*restarted, {});
    CHECK(r.status.ok() && r.sequence == 3);
    CHECK(plc.countRequests(kFc03) == 2);
    CHECK(plc.connections() == 2);
}

// 测量项多于 max_count：只写前 max_count 项，标志 bit0 置 1，总判定按全部测量项算。
void testMoreThanMaxCount(const oi::Registry& reg) {
    MockPlc plc;
    CHECK(plc.start());
    plc.setReg(10, 0x5555);
    oi::Params params = plcParams(plc.port());
    params["max_count"] = std::int64_t{2};
    std::unique_ptr<oi::IOperator> op = makeOp(reg, params);
    CHECK(op != nullptr);
    if (!op) return;
    const RunResult r =
        runOnce(*op, {measurement(1.0, oi::Verdict::kPass), measurement(2.0, oi::Verdict::kPass),
                      measurement(3.0, oi::Verdict::kFail)});
    CHECK(r.status.ok());
    CHECK(plc.reg(1) == 2 && plc.reg(2) == 2 && plc.reg(3) == 1);
    CHECK(joinWords(plc.reg(4), plc.reg(5), true) == floatBits(1.0f));
    CHECK(joinWords(plc.reg(6), plc.reg(7), true) == floatBits(2.0f));
    CHECK(plc.reg(8) == 1 && plc.reg(9) == 1);
    CHECK(plc.reg(10) == 0x5555);  // 寄存器区是 0~9
}

// 寄存器区超过 123 个寄存器时分几次 FC16 写，最后才写序号。
void testChunkedWrites(const oi::Registry& reg) {
    MockPlc plc;
    CHECK(plc.start());
    oi::Params params = plcParams(plc.port());
    params["start_address"] = std::int64_t{1000};
    params["max_count"] = std::int64_t{100};  // 4 + 300 = 304 个寄存器
    std::unique_ptr<oi::IOperator> op = makeOp(reg, params);
    CHECK(op != nullptr);
    if (!op) return;
    std::vector<oi::Measurement> ms;
    for (int i = 0; i < 100; ++i) {
        ms.push_back(measurement(i, i % 2 == 0 ? oi::Verdict::kPass : oi::Verdict::kFail));
    }
    const RunResult r = runOnce(*op, ms);
    CHECK(r.status.ok());
    const std::vector<MockPlc::Request> reqs = plc.requests();
    CHECK(reqs.size() == 5);
    if (reqs.size() == 5) {
        CHECK(reqs[1].function == kFc16 && reqs[1].address == 1001 && reqs[1].count == 123);
        CHECK(reqs[2].function == kFc16 && reqs[2].address == 1124 && reqs[2].count == 123);
        CHECK(reqs[3].function == kFc16 && reqs[3].address == 1247 && reqs[3].count == 57);
        CHECK(reqs[4].function == kFc06 && reqs[4].address == 1000);
    }
    CHECK(plc.reg(1002) == 100);
    CHECK(joinWords(plc.reg(1004 + 2 * 61), plc.reg(1005 + 2 * 61), true) == floatBits(61.0f));
    CHECK(joinWords(plc.reg(1004 + 2 * 99), plc.reg(1005 + 2 * 99), true) == floatBits(99.0f));
    CHECK(plc.reg(1204) == 1 && plc.reg(1205) == 2 && plc.reg(1303) == 2);
}

// 异常响应：返回 kUnavailable，消息里有功能码、异常码和 PLC 地址；连接断开，不重试；
// 下一次 run() 重连，读回序号后接着写。
void testExceptionResponse(const oi::Registry& reg) {
    MockPlc plc;
    CHECK(plc.start());
    std::unique_ptr<oi::IOperator> op = makeOp(reg, plcParams(plc.port()));
    CHECK(op != nullptr);
    if (!op) return;
    RunResult r = runOnce(*op, {measurement(1.0, oi::Verdict::kPass)});
    CHECK(r.status.ok() && r.sequence == 1);
    plc.injectFault(MockPlc::Fault::kException, kFc16, 2);
    r = runOnce(*op, {measurement(1.0, oi::Verdict::kPass)});
    CHECK(r.status.code() == oi::StatusCode::kUnavailable);
    const std::string& msg = r.status.message();
    CHECK(contains(msg, "io.modbus_tcp") && contains(msg, "FC16") &&
          contains(msg, "address 1, 51 registers") && contains(msg, "exception 2") &&
          contains(msg, "illegal data address") &&
          contains(msg, "127.0.0.1:" + std::to_string(plc.port())));
    CHECK(plc.connections() == 1);  // 异常响应不重试
    r = runOnce(*op, {measurement(1.0, oi::Verdict::kPass)});
    CHECK(r.status.ok() && r.sequence == 2);
    CHECK(plc.connections() == 2);
    CHECK(plc.countRequests(kFc03) == 2);
    CHECK(plc.reg(0) == 2);
}

// 错误的应答和新连接上的断开：报错（新连接不重试），下一次 run() 正常。
void testInvalidResponses(const oi::Registry& reg) {
    MockPlc plc;
    CHECK(plc.start());
    struct Case {
        MockPlc::Fault fault;
        std::uint8_t function;
        const char* expected;
    };
    const Case cases[] = {
        {MockPlc::Fault::kWrongTransactionId, kFc16, "transaction id"},
        {MockPlc::Fault::kWrongProtocol, kFc06, "protocol identifier 1"},
        {MockPlc::Fault::kWrongEcho, kFc06, "echo does not match"},
        {MockPlc::Fault::kWrongEcho, kFc16, "address or quantity"},
        {MockPlc::Fault::kException, kFc03, "FC03 read holding registers (address 0, 1 register)"},
        {MockPlc::Fault::kCloseWithoutReply, kFc16, "FC16"},
    };
    for (const Case& c : cases) {
        std::unique_ptr<oi::IOperator> op = makeOp(reg, plcParams(plc.port()));
        CHECK(op != nullptr);
        if (!op) return;
        plc.injectFault(c.fault, c.function);
        RunResult r = runOnce(*op, {measurement(1.0, oi::Verdict::kPass)});
        const bool ok = r.status.code() == oi::StatusCode::kUnavailable &&
                        contains(r.status.message(), c.expected);
        if (!ok) std::cerr << "  expected \"" << c.expected << "\"\n";
        CHECK(ok);
        r = runOnce(*op, {measurement(1.0, oi::Verdict::kPass)});
        CHECK(r.status.ok());
    }
}

// PLC 不应答：在 timeout_ms 后返回 kUnavailable（新连接不重试）；下一次 run() 重连成功。
void testTimeout(const oi::Registry& reg) {
    MockPlc plc;
    CHECK(plc.start());
    oi::Params params = plcParams(plc.port());
    params["timeout_ms"] = std::int64_t{300};
    std::unique_ptr<oi::IOperator> op = makeOp(reg, params);
    CHECK(op != nullptr);
    if (!op) return;
    plc.injectFault(MockPlc::Fault::kNoReply, kFc06);
    const auto t0 = std::chrono::steady_clock::now();
    RunResult r = runOnce(*op, {measurement(1.0, oi::Verdict::kPass)});
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    CHECK(r.status.code() == oi::StatusCode::kUnavailable);
    CHECK(contains(r.status.message(), "FC06") && contains(r.status.message(), "timed out"));
    CHECK(ms >= 250 && ms < 3000);
    r = runOnce(*op, {measurement(1.0, oi::Verdict::kPass)});
    CHECK(r.status.ok() && r.sequence == 1);  // 上次的序号没写成，PLC 上还是 0
}

// PLC 在两次运行之间断开了连接（例如空闲超时）：重连后重写一次，这一件不丢。
void testRetryAfterIdleDisconnect(const oi::Registry& reg) {
    MockPlc plc;
    CHECK(plc.start());
    std::unique_ptr<oi::IOperator> op = makeOp(reg, plcParams(plc.port()));
    CHECK(op != nullptr);
    if (!op) return;
    plc.injectFault(MockPlc::Fault::kCloseAfterReply, kFc06);
    RunResult r = runOnce(*op, {measurement(1.0, oi::Verdict::kPass)});
    CHECK(r.status.ok() && r.sequence == 1);
    r = runOnce(*op, {measurement(2.0, oi::Verdict::kFail)});
    CHECK(r.status.ok() && r.sequence == 2);
    CHECK(plc.connections() == 2);
    CHECK(plc.countRequests(kFc03) == 2);
    CHECK(plc.reg(0) == 2 && plc.reg(1) == 2);
}

// PLC 关掉了：连着的连接重试也连不上，返回 kUnavailable；PLC 没开时第一次就连不上。
void testPlcGone(const oi::Registry& reg) {
    MockPlc plc(300);
    CHECK(plc.start());
    const std::uint16_t port = plc.port();
    oi::Params params = plcParams(port);
    params["timeout_ms"] = std::int64_t{3000};  // Windows 上连接被拒要重试约 2 秒才报错
    std::unique_ptr<oi::IOperator> op = makeOp(reg, params);
    CHECK(op != nullptr);
    if (!op) return;
    RunResult r = runOnce(*op, {measurement(1.0, oi::Verdict::kPass)});
    CHECK(r.status.ok());
    plc.stop();  // 空闲 300 毫秒后断开连接并停止监听
    r = runOnce(*op, {measurement(1.0, oi::Verdict::kPass)});
    CHECK(r.status.code() == oi::StatusCode::kUnavailable);
    CHECK(contains(r.status.message(), "cannot connect to 127.0.0.1:" + std::to_string(port)));
    r = runOnce(*op, {measurement(1.0, oi::Verdict::kPass)});
    CHECK(r.status.code() == oi::StatusCode::kUnavailable);
    CHECK(contains(r.status.message(), "cannot connect"));
}

// 流程文件：example.threshold_count 统计亮点，接到 io.modbus_tcp 写进 PLC。
void testFlow(const oi::Registry& reg) {
    MockPlc plc;
    CHECK(plc.start());
    const std::string json = R"({
  "format": "openinspect.flow",
  "version": 1,
  "name": "Modbus 输出测试",
  "inputs": [{"name": "image", "type": "Image"}],
  "nodes": [
    {"id": "count", "op": "example.threshold_count",
     "params": {"threshold": 100, "max_count": 10}, "inputs": {"image": "input.image"}},
    {"id": "plc", "op": "io.modbus_tcp",
     "params": {"host": "127.0.0.1", "port": )" +
                             std::to_string(plc.port()) +
                             R"(, "start_address": 10, "max_count": 4},
     "inputs": {"measurements": "count.measurements"}}
  ],
  "outputs": ["plc.sequence"]
})";
    const fs::path path = fs::temp_directory_path() /
                          ("oi_io_modbus_tcp_flow_" + std::to_string(plc.port()) + ".json");
    std::ofstream(path, std::ios::binary) << json;
    std::unique_ptr<oi::Flow> flow;
    const oi::Status load = oi::Flow::fromFile(path.u8string(), reg, &flow);
    std::error_code ec;
    fs::remove(path, ec);
    if (!load.ok()) std::cerr << "  flow: " << load.message() << "\n";
    CHECK(load.ok());
    if (!load.ok()) return;

    // 8×8 的黑图，对角线上 6 个亮点：亮点数 6 在 0~10 之间，判定 OK。
    oi::Image image = oi::Image::allocate(8, 8, 1, oi::PixelDepth::kU8);
    std::memset(image.data.get(), 0, image.stride * 8);
    for (std::size_t i = 0; i < 6; ++i) image.data.get()[i * image.stride + i] = 200;
    oi::Context ctx;
    ctx.set("input.image", image);
    const oi::Status st = flow->run(ctx);
    if (!st.ok()) std::cerr << "  flow run: " << st.message() << "\n";
    CHECK(st.ok());
    const auto* sequence = ctx.get<std::int64_t>("plc.sequence");
    CHECK(sequence != nullptr && *sequence == 1);
    CHECK(plc.reg(10) == 1 && plc.reg(11) == 1 && plc.reg(12) == 1 && plc.reg(13) == 0);
    CHECK(joinWords(plc.reg(14), plc.reg(15), true) == floatBits(6.0f));
    CHECK(plc.reg(22) == 1);
}

}  // namespace

int main() {
    oi::Registry reg;
    oi::PluginLoader loader;
    for (const char* path : {OI_IO_MODBUS_TCP_PLUGIN_PATH, OI_EXAMPLE_THRESHOLD_PLUGIN_PATH}) {
        const oi::Status st = loader.load(path, reg);
        if (!st.ok()) std::cerr << "failed to load " << path << ": " << st.message() << "\n";
        CHECK(st.ok());
        if (!st.ok()) return g_failures;
    }
    testInfoAndInit(reg);
    testFloat32Layout(reg);
    testInt32Cdab(reg);
    testSequence(reg);
    testMoreThanMaxCount(reg);
    testChunkedWrites(reg);
    testExceptionResponse(reg);
    testInvalidResponses(reg);
    testTimeout(reg);
    testRetryAfterIdleDisconnect(reg);
    testPlcGone(reg);
    testFlow(reg);
    if (g_failures == 0) std::cout << "io.modbus_tcp: all tests passed\n";
    return g_failures;
}
