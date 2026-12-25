// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 试跑流程（docs/api/service-api.md 3.11）里不碰服务状态的部分：读请求的正文，找出试跑时不运行的
// 节点并把它们从流程里去掉，把一次运行写成返回的 JSON。
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>

#include "api_json.h"
#include "oi/context.h"
#include "oi/flow.h"
#include "oi/operator.h"
#include "oi/registry.h"
#include "oi/status.h"

namespace oi {
namespace station {

// 试跑请求的正文。
struct TryRequest {
    bool has_content = false;  // 带了 content：试这个内容；没带：跑磁盘上的流程文件
    Json content;
    bool use_frame = true;  // true：用留着的一帧 frame；false：用样图或运行记录
    std::uint64_t frame = 0;
    std::uint64_t sample = 0;
    std::map<std::string, std::uint64_t> samples;
    std::int64_t record = 0;
    bool reload = false;
};

// 重跑传 records，和试跑共用 content、reload。试跑请求的 image 在 frame、sample、samples 和 record
// 中四选一。 content 为 null 和不带一样；外层不认识的字段不管（第 1 节）。不对时返回
// kInvalidArgument。
Status parseTryRequest(const std::string& body, TryRequest* out, Json* records = nullptr);

// 按名字查算子的说明。
using OperatorIndex = std::map<std::string, OperatorInfo>;
OperatorIndex operatorIndex(const Registry& registry);

// 试跑时不运行的节点 ID：算子声明了 side_effects 的节点，以及直接、间接用到它们输出的节点。
// 只看 id、op 都是字符串的节点；节点 ID 有重复，或者 content 不是流程的样子时返回空，
// 原样加载，由 Flow::fromJson 报错。
std::set<std::string> skippedNodes(const Json& content, const OperatorIndex& ops);

// 去掉 skipped 里的节点，以及 outputs 里指向它们的项，别的原样留着。
Json withoutNodes(const Json& content, const std::set<std::string>& skipped);

// 返回的 nodes：按 content 里 nodes 的顺序，每个节点 {"id", "op", "state", "elapsed_ms", "error",
// "outputs"}。report、ctx 是这次运行的；跑了的节点（ok、error）给出 ctx 里它写出的全部输出端口。
Json tryNodesJson(const Json& content, const std::set<std::string>& skipped,
                  const FlowRunReport& report, const Context& ctx, const OperatorIndex& ops);

// 返回的 error：运行没出错时为 null；出错时为 {"code", "message", "node"}，
// 对应不到节点时不写 node。
Json tryErrorJson(const Status& run_status, const FlowRunReport& report);

}  // namespace station
}  // namespace oi
