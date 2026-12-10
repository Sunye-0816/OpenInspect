// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "self_check.h"

#include <httplib.h>

#include <ctime>
#include <string>

#include "api_json.h"

namespace oi {
namespace station {

std::string selfCheckAddress(const std::string& listen_address) {
    if (listen_address == "0.0.0.0" || listen_address == "localhost") return "127.0.0.1";
    if (listen_address == "::") return "::1";
    return listen_address;
}

Status requestServiceInfo(const std::string& address, int port, std::string* body) {
    constexpr time_t kTimeoutSec = 5;
    const std::string host = address.find(':') != std::string::npos ? "[" + address + "]" : address;
    const std::string url = "http://" + host + ":" + std::to_string(port) + "/api/v1/info";
    httplib::Client cli(address, port);
    cli.set_connection_timeout(kTimeoutSec);
    cli.set_read_timeout(kTimeoutSec);
    const httplib::Result res = cli.Get("/api/v1/info");
    if (!res) {
        return Status(StatusCode::kUnavailable,
                      "cannot reach " + url + ": " + httplib::to_string(res.error()));
    }
    if (res->status != 200) {
        return Status(StatusCode::kInternal,
                      url + " returned HTTP " + std::to_string(res->status) + ": " + res->body);
    }
    Json info = Json::parse(res->body, nullptr, false);
    const bool is_info = info.is_object() && info["service"] == "oi_station" &&
                         info["api_version"].is_number_integer();
    if (!is_info) {
        return Status(StatusCode::kInternal,
                      url + " did not return the service information: " + res->body);
    }
    *body = res->body;
    return Status::Ok();
}

}  // namespace station
}  // namespace oi
