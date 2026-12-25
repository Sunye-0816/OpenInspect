// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "run_test_support.h"
namespace station_test {
inline Json multiStation(const fs::path& dir, bool wired = false) {
    auto config = station("box", "0");
    auto flow = Json::parse(fileText(fs::u8path(config.at("flow").get<std::string>())));
    flow["inputs"] = Json::array();
    config["cameras"] = Json::array();
    for (auto name : {"top", "side"}) {
        flow["inputs"].push_back({{"name", name}, {"type", "Image"}});
        const int i = static_cast<int>(config["cameras"].size());
        Json cam = {{"driver", wired ? "acquire.fake" : "acquire.test_pattern"},
                    {"id", wired ? std::to_string(i) : "pattern-" + std::to_string(i + 1)},
                    {"input", name}};
        if (wired)
            cam["features"] = Json::parse(
                R"([{"name":"TriggerMode","value":"On"},{"name":"TriggerSource","value":"Line0"}])");
        else
            cam["trigger"] = "command";
        config["cameras"].push_back(cam);
    }
    flow["nodes"][0]["inputs"]["image"] = "input.side";
    auto node = flow["nodes"][0];
    node["id"] = "primary";
    node["inputs"]["image"] = "input.top";
    flow["nodes"].push_back(node);
    flow["outputs"].push_back("primary.measurements");
    writeFile(dir / "multi.json", flow.dump());
    config["flow"] = "multi.json";
    config["grab_timeout_ms"] = 500;
    Json file = {
        {"format", "openinspect.station"}, {"version", 2}, {"stations", Json::array({config})}};
    writeFile(dir / "station.json", file.dump());
    return file;
}
}  // namespace station_test
