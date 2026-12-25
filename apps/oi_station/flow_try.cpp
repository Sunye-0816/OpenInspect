// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "flow_try.h"

#include <cmath>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "output_json.h"

namespace oi {
namespace station {
namespace {

Status invalid(const std::string& message) { return {StatusCode::kInvalidArgument, message}; }

Json number(double v) { return std::isfinite(v) ? Json(v) : Json(nullptr); }

// obj 里 key 的值；obj 不是对象、没有这个键时返回 nullptr。
const Json* member(const Json& obj, const char* key) {
    if (!obj.is_object()) return nullptr;
    const auto it = obj.find(key);
    return it == obj.end() ? nullptr : &*it;
}

const std::string* stringMember(const Json& obj, const char* key) {
    const Json* v = member(obj, key);
    return v != nullptr && v->is_string() ? &v->get_ref<const std::string&>() : nullptr;
}

// 来源键、流程输出 "<节点ID>.<端口名>" 里的节点 ID；没有点时为空。
std::string sourceNode(const std::string& key) {
    const std::size_t dot = key.find('.');
    return dot == std::string::npos ? std::string() : key.substr(0, dot);
}

// 用到了 skipped 里某个节点的输出。
bool usesSkipped(const Json& node, const std::set<std::string>& skipped) {
    const Json* inputs = member(node, "inputs");
    if (inputs == nullptr || !inputs->is_object()) return false;
    for (const auto& item : inputs->items()) {
        if (item.value().is_string() &&
            skipped.count(sourceNode(item.value().get_ref<const std::string&>())) != 0) {
            return true;
        }
    }
    return false;
}

}  // namespace

Status parseTryRequest(const std::string& body, TryRequest* out, Json* records) {
    const Json j = Json::parse(body, nullptr, false);
    if (!j.is_object()) {
        return invalid("the body must be a JSON object such as {\"image\": {\"frame\": 1}}");
    }
    TryRequest r;
    const Json* content = member(j, "content");
    if (content != nullptr && !content->is_null()) {
        if (!content->is_object()) return invalid("content must be a flow (a JSON object)");
        r.has_content = true;
        r.content = *content;
    }
    const Json* reload = member(j, "reload");
    if (reload != nullptr && !reload->is_null()) {
        if (!reload->is_boolean()) return invalid("reload must be true or false");
        r.reload = reload->get<bool>();
    }
    if (records) {
        auto* selection = member(j, "records");
        if (!selection || !selection->is_object()) return invalid("records must be an object");
        *records = *selection;
        *out = std::move(r);
        return Status::Ok();
    }
    const char* image_rule = "image must specify exactly one of frame, sample, samples or record";
    const Json* image = member(j, "image");
    if (image == nullptr || !image->is_object()) return invalid(image_rule);
    const Json* frame = member(*image, "frame");
    const Json* sample = member(*image, "sample");
    const Json* samples = member(*image, "samples");
    const Json* record = member(*image, "record");
    if ((frame != nullptr) + (sample != nullptr) + (samples != nullptr) + (record != nullptr) != 1)
        return invalid(image_rule);
    if (frame != nullptr) {
        if (!frame->is_number_unsigned()) {
            return invalid("image.frame must be a non-negative integer");
        }
        r.frame = frame->get<std::uint64_t>();
    } else if (samples) {
        if (!samples->is_object()) return invalid("image.samples must be an object");
        r.use_frame = false;
        for (const auto& item : samples->items()) {
            if (!item.value().is_number_unsigned() || item.value() == 0)
                return invalid("sample ids must be positive integers");
            r.samples[item.key()] = item.value().get<std::uint64_t>();
        }
    } else if (record) {
        if (!record->is_number_unsigned() || *record == 0 ||
            record->get<std::uint64_t>() > INT64_MAX)
            return invalid("image.record must be a positive record id");
        r.use_frame = false;
        r.record = record->get<std::int64_t>();
    } else {
        if (!sample->is_number_unsigned() || sample->get<std::uint64_t>() == 0) {
            return invalid("image.sample must be a positive integer");
        }
        r.use_frame = false;
        r.sample = sample->get<std::uint64_t>();
    }
    *out = std::move(r);
    return Status::Ok();
}

OperatorIndex operatorIndex(const Registry& registry) {
    OperatorIndex index;
    for (auto& info : registry.list()) {
        std::string name = info.name;
        index.emplace(std::move(name), std::move(info));
    }
    return index;
}

std::set<std::string> skippedNodes(const Json& content, const OperatorIndex& ops) {
    const Json* nodes = member(content, "nodes");
    if (nodes == nullptr || !nodes->is_array()) return {};
    std::set<std::string> ids;
    for (const auto& node : *nodes) {
        const std::string* id = stringMember(node, "id");
        if (id != nullptr && !ids.insert(*id).second) return {};  // 重复的 ID 留给加载时报错
    }
    std::set<std::string> skipped;
    for (const auto& node : *nodes) {
        const std::string* id = stringMember(node, "id");
        const std::string* op = stringMember(node, "op");
        if (id == nullptr || op == nullptr) continue;
        const auto it = ops.find(*op);
        if (it != ops.end() && it->second.side_effects) skipped.insert(*id);
    }
    // 再去掉用到它们输出的节点，一直到没有新的（节点可以写在它的上游前面）。
    bool changed = !skipped.empty();
    while (changed) {
        changed = false;
        for (const auto& node : *nodes) {
            const std::string* id = stringMember(node, "id");
            if (id == nullptr || stringMember(node, "op") == nullptr || skipped.count(*id) != 0) {
                continue;
            }
            if (usesSkipped(node, skipped)) {
                skipped.insert(*id);
                changed = true;
            }
        }
    }
    return skipped;
}

Json withoutNodes(const Json& content, const std::set<std::string>& skipped) {
    Json out = content;
    const Json* nodes = member(content, "nodes");
    if (nodes == nullptr || !nodes->is_array()) return out;
    Json kept_nodes = Json::array();
    for (const auto& node : *nodes) {
        const std::string* id = stringMember(node, "id");
        if (id != nullptr && skipped.count(*id) != 0) continue;
        kept_nodes.push_back(node);
    }
    out["nodes"] = std::move(kept_nodes);
    const Json* outputs = member(content, "outputs");
    if (outputs != nullptr && outputs->is_array()) {
        Json kept_outputs = Json::array();
        for (const auto& item : *outputs) {
            if (item.is_string() &&
                skipped.count(sourceNode(item.get_ref<const std::string&>())) != 0) {
                continue;
            }
            kept_outputs.push_back(item);
        }
        out["outputs"] = std::move(kept_outputs);
    }
    return out;
}

Json tryNodesJson(const Json& content, const std::set<std::string>& skipped,
                  const FlowRunReport& report, const Context& ctx, const OperatorIndex& ops) {
    std::map<std::string, const NodeRunRecord*> ran;
    for (const auto& record : report.nodes) ran[record.node_id] = &record;
    Json list = Json::array();
    const Json* nodes = member(content, "nodes");
    if (nodes == nullptr || !nodes->is_array()) return list;
    for (const auto& node : *nodes) {
        const std::string* id = stringMember(node, "id");
        const std::string* op = stringMember(node, "op");
        if (id == nullptr || op == nullptr) continue;  // 加载通过了就不会有
        Json j;
        j["id"] = *id;
        j["op"] = *op;
        Json outputs = Json::object();
        const auto record = ran.find(*id);
        if (skipped.count(*id) != 0 || record == ran.end()) {
            j["state"] = skipped.count(*id) != 0 ? "skipped" : "not_run";
            j["elapsed_ms"] = nullptr;
            j["error"] = nullptr;
        } else {
            const Status& st = record->second->status;
            j["state"] = st.ok() ? "ok" : "error";
            j["elapsed_ms"] = number(record->second->elapsed_ms);
            if (st.ok()) {
                j["error"] = nullptr;
            } else {
                j["error"]["code"] = statusCodeName(st.code());
                j["error"]["message"] = st.message();
            }
            // 全部输出端口，不只是流程输出；出错的节点给出它已经写出的。
            const auto info = ops.find(*op);
            if (info != ops.end()) {
                for (const auto& port : info->second.outputs) {
                    if (const Value* value = ctx.find(*id + "." + port.name)) {
                        outputs[port.name] = outputToJson(*value);
                    }
                }
            }
        }
        j["outputs"] = std::move(outputs);
        list.push_back(std::move(j));
    }
    return list;
}

Json tryErrorJson(const Status& run_status, const FlowRunReport& report) {
    if (run_status.ok()) return nullptr;
    Json j;
    j["code"] = statusCodeName(run_status.code());
    j["message"] = run_status.message();
    // 出错的节点是执行记录的最后一个；跑之前检查输入不通过时没有记录。
    if (!report.nodes.empty() && !report.nodes.back().status.ok()) {
        j["node"] = report.nodes.back().node_id;
    }
    return j;
}

}  // namespace station
}  // namespace oi
