// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "output_input.h"

#include <set>
namespace oi::station {
namespace {
std::string text(const Json& obj, const std::string& key) {
    auto it = obj.find(key);
    return it != obj.end() && it->is_string() ? it->get<std::string>() : "";
}
struct Graph {
    OutputInputs known;
    std::map<std::string, std::vector<std::string>> upstream;
    std::set<std::string> visiting;

    std::string resolve(const std::string& key) {
        if (auto it = known.find(key); it != known.end()) return it->second;
        auto node = upstream.find(key);
        if (node == upstream.end() || !visiting.insert(key).second) return {};
        std::string input;
        for (auto& source : node->second) {
            auto candidate = resolve(source);
            if (candidate.empty() || (!input.empty() && input != candidate)) {
                input.clear();
                break;
            }
            input = candidate;
        }
        visiting.erase(key);
        return known[key] = input;
    }
};
}  // namespace
OutputInputs outputInputs(const Json& flow, const std::vector<OperatorInfo>& operators) {
    if (!flow.contains("nodes") || !flow["nodes"].is_array()) return {};
    Graph graph;
    if (flow.contains("inputs"))
        for (auto& port : flow["inputs"]) {
            const auto name = text(port, "name");
            if (!name.empty() && text(port, "type") == "Image") graph.known["input." + name] = name;
        }
    std::map<std::string, const OperatorInfo*> types;
    for (auto& info : operators) types[info.name] = &info;
    for (auto& node : flow["nodes"]) {
        const auto id = text(node, "id");
        auto op = types.find(text(node, "op"));
        if (id.empty() || op == types.end() || !node.contains("inputs")) continue;
        std::vector<std::string> images, other;
        for (auto& port : op->second->inputs)
            (port.type == "Image" ? images : other).push_back(text(node["inputs"], port.name));
        graph.upstream[id] = images.empty() ? other : images;
        for (auto& port : op->second->outputs) graph.upstream[id + "." + port.name] = {id};
    }
    for (auto& entry : graph.upstream) graph.resolve(entry.first);
    return graph.known;
}
Json outputInput(const OutputInputs& sources, const std::string& key) {
    const auto it = sources.find(key);
    return it == sources.end() || it->second.empty() ? Json(nullptr) : Json(it->second);
}
}  // namespace oi::station
