// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/flow.h"

#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <utility>
#include <variant>

#include "json.h"

namespace oi {

const char* valueTypeName(const Value& value) {
    // 顺序必须与 types.h 里 Value 的类型顺序一致。
    static constexpr const char* kNames[] = {"std::monostate",
                                             "bool",
                                             "std::int64_t",
                                             "double",
                                             "std::string",
                                             "Image",
                                             "Region",
                                             "Pose2D",
                                             "std::vector<Pose2D>",
                                             "std::vector<Detection>",
                                             "std::vector<Measurement>",
                                             "AnomalyResult",
                                             "std::vector<Line2D>",
                                             "std::vector<Circle2D>"};
    static_assert(sizeof(kNames) / sizeof(kNames[0]) == std::variant_size_v<Value>,
                  "update kNames when oi::Value changes");
    return kNames[value.index()];
}

namespace {

constexpr const char* kFormatName = "openinspect.flow";
constexpr std::int64_t kFormatVersion = 1;
constexpr const char* kInputNodeId = "input";

using Clock = std::chrono::steady_clock;

double elapsedMs(Clock::time_point since) {
    return std::chrono::duration<double, std::milli>(Clock::now() - since).count();
}

Status invalid(const json::Value& at, const std::string& message) {
    return {StatusCode::kInvalidArgument, at.position() + ": " + message};
}

// 节点 ID 和流程输入名：字母、数字、下划线，不以数字开头。
bool isValidId(const std::string& id) {
    if (id.empty()) return false;
    for (std::size_t i = 0; i < id.size(); ++i) {
        const char c = id[i];
        const bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        const bool digit = c >= '0' && c <= '9';
        if (!alpha && !(digit && i > 0)) return false;
    }
    return true;
}

bool endsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// 数字转成简短的文字，例如 255、0.7，用于错误信息。
std::string formatNumber(double v) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << v;
    return os.str();
}

Status checkKeys(const json::Value& object, const std::set<std::string>& allowed,
                 const std::string& what) {
    for (const auto& member : object.asObject()) {
        if (allowed.count(member.first) == 0) {
            return invalid(member.second, "unknown key \"" + member.first + "\" in " + what);
        }
    }
    return Status::Ok();
}

// 读取可选的字符串字段；字段存在但不是字符串时报错。
Status optionalString(const json::Value& object, const char* key, const std::string& what,
                      std::string* out) {
    const json::Value* v = object.find(key);
    if (v == nullptr) return Status::Ok();
    if (!v->isString()) return invalid(*v, what + " \"" + key + "\" must be a string");
    *out = v->asString();
    return Status::Ok();
}

std::string nodeLabel(const std::string& id) { return "node \"" + id + "\""; }

struct Node {
    std::string id;
    std::string op;
    OperatorInfo info;
    std::shared_ptr<IOperator> instance;  // 只改参数时和原来的流程共用没变的
    Params params;
    std::vector<std::string> input_keys;   // 与 info.inputs 的顺序一致
    std::vector<std::string> output_keys;  // 与 info.outputs 的顺序一致
    std::vector<std::size_t> depends_on;   // 依赖的节点在声明顺序里的下标
    const json::Value* spec = nullptr;     // 节点的 JSON，只在加载期间有效
};

// 按算子声明的参数类型转换一个参数值。
Status convertParam(const Node& node, const json::Value& value, const ParamDef& def,
                    const std::string& base_dir, ParamValue* out) {
    const std::string where = nodeLabel(node.id) + " parameter \"" + def.name + "\"";
    if (std::holds_alternative<bool>(def.default_value)) {
        if (!value.isBool()) return invalid(value, where + " must be true or false");
        *out = value.asBool();
        return Status::Ok();
    }
    if (std::holds_alternative<std::string>(def.default_value)) {
        if (!value.isString()) return invalid(value, where + " must be a string");
        std::string s = value.asString();
        if (!def.choices.empty()) {
            std::string allowed;
            bool found = false;
            for (const ParamChoice& choice : def.choices) {
                if (choice.value == s) found = true;
                allowed += (allowed.empty() ? "\"" : ", \"") + choice.value + "\"";
            }
            if (!found) return invalid(value, where + " must be one of " + allowed);
        }
        // 名字以 _path 结尾的参数：相对路径按流程文件所在目录解析。
        if (!s.empty() && !base_dir.empty() && endsWith(def.name, "_path")) {
            const std::filesystem::path p = std::filesystem::u8path(s);
            if (p.is_relative()) {
                s = (std::filesystem::u8path(base_dir) / p).lexically_normal().u8string();
            }
        }
        *out = std::move(s);
        return Status::Ok();
    }
    double numeric = 0.0;
    if (std::holds_alternative<std::int64_t>(def.default_value)) {
        if (!value.isInt()) return invalid(value, where + " must be an integer");
        *out = value.asInt();
        numeric = static_cast<double>(value.asInt());
    } else {
        if (!value.isNumber()) return invalid(value, where + " must be a number");
        *out = value.asDouble();
        numeric = value.asDouble();
    }
    if (def.min < def.max && (numeric < def.min || numeric > def.max)) {
        return invalid(value, where + " must be between " + formatNumber(def.min) + " and " +
                                  formatNumber(def.max));
    }
    return Status::Ok();
}

Status parseParams(const json::Value* params, const std::string& base_dir, Node* node) {
    if (params == nullptr) return Status::Ok();
    if (!params->isObject()) {
        return invalid(*params, nodeLabel(node->id) + " \"params\" must be an object");
    }
    for (const auto& member : params->asObject()) {
        const ParamDef* def = nullptr;
        for (const auto& d : node->info.params) {
            if (d.name == member.first) def = &d;
        }
        if (def == nullptr) {
            return invalid(member.second, nodeLabel(node->id) + ": operator \"" + node->op +
                                              "\" has no parameter \"" + member.first + "\"");
        }
        ParamValue converted;
        Status st = convertParam(*node, member.second, *def, base_dir, &converted);
        if (!st.ok()) return st;
        node->params[member.first] = std::move(converted);
    }
    return Status::Ok();
}

// 加载好的流程内容。放在匿名命名空间里，由 Flow::Impl 持有。
struct FlowData {
    std::string name;
    std::vector<PortDef> inputs;
    std::vector<std::string> outputs;
    std::string part_id_from;
    std::vector<std::string> order;
    std::vector<Node> nodes;  // 按执行顺序
};

// 只改参数时，原来的流程里 ID 和算子都相同的节点；没有时返回 nullptr。
const Node* findPrevious(const FlowData* previous, const Node& node) {
    if (previous == nullptr) return nullptr;
    for (const Node& old : previous->nodes) {
        if (old.id == node.id) return old.op == node.op ? &old : nullptr;
    }
    return nullptr;
}

// 解析一个节点的 id、op、params，并创建算子实例。端口连线等全部节点读完以后再解析。
// 参数和 previous 里一样的，直接共用那里的实例。
Status parseNode(const json::Value& v, const Registry& registry, const std::string& base_dir,
                 const FlowData* previous, Node* node) {
    if (!v.isObject()) return invalid(v, "each entry of \"nodes\" must be an object");
    Status st = checkKeys(v, {"id", "op", "params", "inputs", "description", "ui"}, "a node");
    if (!st.ok()) return st;
    const json::Value* id = v.find("id");
    if (id == nullptr || !id->isString()) return invalid(v, "a node needs a string \"id\"");
    if (!isValidId(id->asString())) {
        return invalid(*id, "invalid node id \"" + id->asString() +
                                "\" (use letters, digits and '_', not starting with a digit)");
    }
    if (id->asString() == kInputNodeId) {
        return invalid(*id, "node id \"input\" is reserved for the flow inputs");
    }
    node->id = id->asString();
    const json::Value* op = v.find("op");
    if (op == nullptr || !op->isString()) {
        return invalid(v, nodeLabel(node->id) + " needs a string \"op\"");
    }
    node->op = op->asString();
    node->spec = &v;
    if (const Node* old = findPrevious(previous, *node)) {
        // 按那个实例自己的声明读：同名的算子可能已经换过（Registry::replace），端口和参数都变了。
        node->info = old->info;
        if (parseParams(v.find("params"), base_dir, node).ok() && node->params == old->params) {
            node->instance = old->instance;
            return Status::Ok();
        }
        node->params.clear();
    }
    node->instance = registry.create(node->op);
    if (!node->instance) {
        return {StatusCode::kNotFound, op->position() + ": " + nodeLabel(node->id) +
                                           ": unknown operator \"" + node->op + "\""};
    }
    node->info = node->instance->info();
    return parseParams(v.find("params"), base_dir, node);
}

// 把 "<节点ID>.<端口名>" 拆成两半；格式不对时返回 false。
bool splitKey(const std::string& key, std::string* node_id, std::string* port) {
    const std::size_t dot = key.find('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 == key.size()) return false;
    *node_id = key.substr(0, dot);
    *port = key.substr(dot + 1);
    return true;
}

Status buildFlow(const json::Value& root, const Registry& registry, const std::string& base_dir,
                 const FlowData* previous, FlowData* impl) {
    if (!root.isObject()) return invalid(root, "a flow must be a JSON object");
    Status st = checkKeys(root,
                          {"format", "version", "name", "description", "inputs", "nodes", "outputs",
                           "part_id_from", "ui"},
                          "the flow");
    if (!st.ok()) return st;

    const json::Value* format = root.find("format");
    if (format == nullptr || !format->isString() || format->asString() != kFormatName) {
        return invalid(format ? *format : root,
                       std::string("\"format\" must be \"") + kFormatName + "\"");
    }
    const json::Value* version = root.find("version");
    if (version == nullptr || !version->isInt()) {
        return invalid(version ? *version : root, "\"version\" must be an integer");
    }
    if (version->asInt() != kFormatVersion) {
        return invalid(*version, "unsupported flow version " + std::to_string(version->asInt()) +
                                     " (this build reads version " +
                                     std::to_string(kFormatVersion) + ")");
    }
    st = optionalString(root, "name", "flow", &impl->name);
    if (!st.ok()) return st;
    std::string ignored;
    st = optionalString(root, "description", "flow", &ignored);
    if (!st.ok()) return st;

    // 每个可用来源键（"input.<名称>" 和 "<节点ID>.<端口名>"）的类型。
    std::map<std::string, std::string> source_types;

    if (const json::Value* inputs = root.find("inputs")) {
        if (!inputs->isArray()) return invalid(*inputs, "\"inputs\" must be an array");
        for (const auto& item : inputs->asArray()) {
            if (!item.isObject()) return invalid(item, "each flow input must be an object");
            st = checkKeys(item, {"name", "type", "description"}, "a flow input");
            if (!st.ok()) return st;
            const json::Value* name = item.find("name");
            const json::Value* type = item.find("type");
            if (name == nullptr || !name->isString() || !isValidId(name->asString())) {
                return invalid(name ? *name : item,
                               "a flow input needs a \"name\" made of letters, digits and '_'");
            }
            if (type == nullptr || !type->isString() || type->asString().empty()) {
                return invalid(type ? *type : item,
                               "flow input \"" + name->asString() + "\" needs a string \"type\"");
            }
            const std::string key = std::string(kInputNodeId) + "." + name->asString();
            if (!source_types.emplace(key, type->asString()).second) {
                return invalid(*name, "duplicate flow input \"" + name->asString() + "\"");
            }
            impl->inputs.push_back({name->asString(), type->asString()});
        }
    }

    const json::Value* nodes = root.find("nodes");
    if (nodes == nullptr || !nodes->isArray() || nodes->asArray().empty()) {
        return invalid(nodes ? *nodes : root, "\"nodes\" must be a non-empty array");
    }
    std::vector<Node> declared(nodes->asArray().size());
    std::map<std::string, std::size_t> index_of;
    for (std::size_t i = 0; i < declared.size(); ++i) {
        const json::Value& v = nodes->asArray()[i];
        st = parseNode(v, registry, base_dir, previous, &declared[i]);
        if (!st.ok()) return st;
        if (!index_of.emplace(declared[i].id, i).second) {
            return invalid(*v.find("id"), "duplicate node id \"" + declared[i].id + "\"");
        }
        for (const auto& port : declared[i].info.outputs) {
            const std::string key = declared[i].id + "." + port.name;
            declared[i].output_keys.push_back(key);
            source_types[key] = port.type;
        }
    }

    // 解析每个节点的输入连线，检查类型，记录依赖。
    for (auto& node : declared) {
        const json::Value* inputs = node.spec->find("inputs");
        if (inputs != nullptr && !inputs->isObject()) {
            return invalid(*inputs, nodeLabel(node.id) + " \"inputs\" must be an object");
        }
        if (inputs != nullptr) {
            for (const auto& member : inputs->asObject()) {
                bool known = false;
                for (const auto& port : node.info.inputs) {
                    known = known || port.name == member.first;
                }
                if (!known) {
                    return invalid(member.second, nodeLabel(node.id) + ": operator \"" + node.op +
                                                      "\" has no input port \"" + member.first +
                                                      "\"");
                }
            }
        }
        for (const auto& port : node.info.inputs) {
            const json::Value* source = inputs ? inputs->find(port.name) : nullptr;
            const std::string where = nodeLabel(node.id) + " input \"" + port.name + "\"";
            if (source == nullptr) return invalid(*node.spec, where + " is not connected");
            if (!source->isString()) {
                return invalid(*source, where + " must be a string \"<node id>.<port>\"");
            }
            const std::string& key = source->asString();
            std::string source_node;
            std::string source_port;
            auto type_it = source_types.find(key);
            if (!splitKey(key, &source_node, &source_port) || type_it == source_types.end()) {
                return invalid(*source, where + ": unknown source \"" + key + "\"");
            }
            if (type_it->second != port.type) {
                return invalid(*source, where + " expects " + port.type + " but \"" + key +
                                            "\" is " + type_it->second);
            }
            node.input_keys.push_back(key);
            if (source_node != kInputNodeId) node.depends_on.push_back(index_of.at(source_node));
        }
    }

    // 拓扑排序。可以执行的节点里总是先选声明在前的，保证顺序确定。
    std::vector<std::size_t> waiting_on(declared.size(), 0);
    std::vector<std::vector<std::size_t>> dependents(declared.size());
    for (std::size_t i = 0; i < declared.size(); ++i) {
        for (std::size_t d : declared[i].depends_on) {
            ++waiting_on[i];
            dependents[d].push_back(i);
        }
    }
    std::set<std::size_t> ready;
    for (std::size_t i = 0; i < declared.size(); ++i) {
        if (waiting_on[i] == 0) ready.insert(i);
    }
    std::vector<std::size_t> order;
    while (!ready.empty()) {
        const std::size_t i = *ready.begin();
        ready.erase(ready.begin());
        order.push_back(i);
        for (std::size_t next : dependents[i]) {
            if (--waiting_on[next] == 0) ready.insert(next);
        }
    }
    if (order.size() != declared.size()) {
        std::string ids;
        for (std::size_t i = 0; i < declared.size(); ++i) {
            if (waiting_on[i] == 0) continue;
            ids += (ids.empty() ? "\"" : ", \"") + declared[i].id + "\"";
        }
        return invalid(*nodes,
                       "the flow has a cycle; these nodes are on it or depend on it: " + ids);
    }

    // 流程输出：没写时为全部节点的全部输出。
    if (const json::Value* outputs = root.find("outputs")) {
        if (!outputs->isArray()) return invalid(*outputs, "\"outputs\" must be an array");
        std::set<std::string> seen;
        for (const auto& item : outputs->asArray()) {
            if (!item.isString()) return invalid(item, "each flow output must be a string");
            const std::string& key = item.asString();
            if (key.rfind(std::string(kInputNodeId) + ".", 0) == 0 ||
                source_types.count(key) == 0) {
                return invalid(item, "unknown flow output \"" + key +
                                         "\" (expected \"<node id>.<output port>\")");
            }
            if (!seen.insert(key).second) {
                return invalid(item, "duplicate flow output \"" + key + "\"");
            }
            impl->outputs.push_back(key);
        }
    } else {
        for (std::size_t i : order) {
            for (const auto& key : declared[i].output_keys) impl->outputs.push_back(key);
        }
    }

    st = optionalString(root, "part_id_from", "flow", &impl->part_id_from);
    if (!st.ok()) return st;
    if (!impl->part_id_from.empty()) {
        const json::Value& at = *root.find("part_id_from");
        const auto type_it = source_types.find(impl->part_id_from);
        if (type_it == source_types.end() ||
            impl->part_id_from.rfind(std::string(kInputNodeId) + ".", 0) == 0) {
            return invalid(at, "unknown \"part_id_from\" output \"" + impl->part_id_from +
                                   "\" (expected \"<node id>.<output port>\")");
        }
        if (type_it->second != "std::string") {
            return invalid(at, "\"part_id_from\" expects std::string but \"" + impl->part_id_from +
                                   "\" is " + type_it->second);
        }
    }

    // 按执行顺序初始化算子。参数没变的节点共用原来的实例，它已经初始化过了。
    for (std::size_t i : order) {
        Node& node = declared[i];
        const Node* old = findPrevious(previous, node);
        Status init_status;
        if (old == nullptr || node.instance != old->instance) {
            try {
                HostServices host;
                host.registry = &registry;
                host.previous = old != nullptr ? old->instance.get() : nullptr;
                node.instance->setHost(host);
                init_status = node.instance->init(node.params);
            } catch (const std::exception& e) {
                init_status = {StatusCode::kInternal, std::string("exception: ") + e.what()};
            } catch (...) {
                init_status = {StatusCode::kInternal, "unknown exception"};
            }
        }
        if (!init_status.ok()) {
            return {init_status.code(), nodeLabel(node.id) + " (" + node.op +
                                            "): init failed: " + init_status.message()};
        }
        node.spec = nullptr;
        impl->order.push_back(node.id);
        impl->nodes.push_back(std::move(node));
    }
    return Status::Ok();
}

}  // namespace

struct Flow::Impl {
    FlowData data;
};

Flow::Flow(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Flow::~Flow() = default;

Status Flow::fromJson(const std::string& json_text, const Registry& registry,
                      std::unique_ptr<Flow>* out, const std::string& base_dir,
                      const Flow* previous) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "Flow::fromJson: out is null"};
    try {
        json::Value root;
        Status st = json::parse(json_text, &root);
        if (!st.ok()) return st;
        auto impl = std::make_unique<Impl>();
        st = buildFlow(root, registry, base_dir,
                       previous != nullptr ? &previous->impl_->data : nullptr, &impl->data);
        if (!st.ok()) return st;
        // 构造函数是私有的，make_unique 用不了；new 出来立即交给 unique_ptr。
        out->reset(new Flow(std::move(impl)));
        return Status::Ok();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, std::string("failed to load flow: ") + e.what()};
    }
}

Status Flow::fromFile(const std::string& utf8_path, const Registry& registry,
                      std::unique_ptr<Flow>* out) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "Flow::fromFile: out is null"};
    try {
        const std::filesystem::path path = std::filesystem::u8path(utf8_path);
        std::ifstream file(path, std::ios::binary);
        if (!file) return {StatusCode::kNotFound, "cannot open flow file " + utf8_path};
        const std::string text((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
        Status st = fromJson(text, registry, out, path.parent_path().u8string());
        if (!st.ok()) return {st.code(), utf8_path + ": " + st.message()};
        return Status::Ok();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, utf8_path + ": " + e.what()};
    }
}

const std::string& Flow::name() const { return impl_->data.name; }
const std::vector<PortDef>& Flow::inputs() const { return impl_->data.inputs; }
const std::vector<std::string>& Flow::outputs() const { return impl_->data.outputs; }
const std::string& Flow::partIdFrom() const { return impl_->data.part_id_from; }
const std::vector<std::string>& Flow::executionOrder() const { return impl_->data.order; }

Status Flow::run(Context& ctx, FlowRunReport* report) {
    const Clock::time_point flow_start = Clock::now();
    if (report != nullptr) *report = FlowRunReport{};
    auto finish = [&](Status st) {
        if (report != nullptr) report->total_ms = elapsedMs(flow_start);
        return st;
    };

    for (const auto& input : impl_->data.inputs) {
        const std::string key = std::string(kInputNodeId) + "." + input.name;
        const Value* value = ctx.find(key);
        if (value == nullptr) {
            return finish({StatusCode::kNotFound, "flow input \"" + key + "\" is missing"});
        }
        if (input.type != valueTypeName(*value)) {
            return finish({StatusCode::kInvalidArgument,
                           "flow input \"" + key + "\" is " + valueTypeName(*value) +
                               " but the flow expects " + input.type});
        }
    }

    for (auto& node : impl_->data.nodes) {
        const Clock::time_point node_start = Clock::now();
        Status st;
        try {
            st = node.instance->run(ctx, node.input_keys, node.output_keys);
        } catch (const std::exception& e) {
            st = {StatusCode::kInternal, std::string("exception: ") + e.what()};
        } catch (...) {
            st = {StatusCode::kInternal, "unknown exception"};
        }
        const double node_ms = elapsedMs(node_start);
        for (std::size_t i = 0; st.ok() && i < node.output_keys.size(); ++i) {
            const Value* value = ctx.find(node.output_keys[i]);
            const std::string& declared = node.info.outputs[i].type;
            if (value == nullptr) {
                st = {StatusCode::kInternal,
                      "did not write output \"" + node.output_keys[i] + "\""};
            } else if (declared != valueTypeName(*value)) {
                st = {StatusCode::kInternal, "wrote " + std::string(valueTypeName(*value)) +
                                                 " to \"" + node.output_keys[i] +
                                                 "\" but declared " + declared};
            }
        }
        if (report != nullptr) report->nodes.push_back({node.id, node.op, node_ms, st});
        if (!st.ok()) {
            return finish({st.code(), nodeLabel(node.id) + " (" + node.op + "): " + st.message()});
        }
    }
    return finish(Status::Ok());
}

}  // namespace oi
