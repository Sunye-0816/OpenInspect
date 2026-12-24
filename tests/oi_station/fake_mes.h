// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 假的 MES，给 test_mes.cpp、test_integration.cpp 用。
#pragma once

#include <httplib.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "run_test_support.h"

namespace station_test {

// 假的 MES：记下收到的每一条，按 reply 应答（默认 200）。
class FakeMes {
public:
    using Reply = std::function<void(const Json& message, httplib::Response& res)>;

    // server 是 https 的服务器，不给时用 http。
    explicit FakeMes(int port = 0, std::unique_ptr<httplib::Server> server = nullptr)
        : owned_(server ? std::move(server) : std::make_unique<httplib::Server>()),
          server_(*owned_) {
        server_.Post("/api", [this](const httplib::Request& req, httplib::Response& res) {
            const Json message = parseText(req.body);
            Reply reply;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                messages_.push_back(message);
                last_ = req;
                reply = reply_;
            }
            if (reply) reply(message, res);
        });
        server_.set_tcp_nodelay(true);
        port_ = port == 0 ? server_.bind_to_any_port("127.0.0.1") : port;
        // 同一个端口刚关掉，系统可能要过一会儿才放出来。
        if (port != 0) CHECK(waitUntil([&] { return server_.bind_to_port("127.0.0.1", port); }));
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }
    ~FakeMes() {
        server_.stop();
        thread_.join();
    }

    int port() const { return port_; }
    void setReply(Reply reply) {
        std::lock_guard<std::mutex> lock(mutex_);
        reply_ = std::move(reply);
    }
    std::size_t count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return messages_.size();
    }
    std::vector<Json> messages() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return messages_;
    }
    // 收到的记录编号，按收到的先后。
    std::vector<std::int64_t> ids() const {
        std::vector<std::int64_t> out;
        for (const auto& m : messages()) out.push_back(m["record"].get<std::int64_t>());
        return out;
    }
    httplib::Request last() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_;
    }

private:
    const std::unique_ptr<httplib::Server> owned_;
    httplib::Server& server_;
    mutable std::mutex mutex_;
    std::vector<Json> messages_;
    httplib::Request last_;
    Reply reply_;
    int port_ = 0;
    std::thread thread_;
};

using Ids = std::vector<std::int64_t>;

inline Ids range(std::int64_t from, std::int64_t to) {
    Ids out;
    for (; from <= to; ++from) out.push_back(from);
    return out;
}

inline FakeMes::Reply status(int code, const std::string& body = "") {
    return [code, body](const Json&, httplib::Response& res) {
        res.status = code;
        res.set_content(body, "application/json");
    };
}

}  // namespace station_test
