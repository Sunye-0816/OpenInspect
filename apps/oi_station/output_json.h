// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程输出的 JSON 写法（docs/api/service-api.md 第 6 节）：每个输出写成
// {"type": <端口类型>, "value": <值>}，type 的写法同 PortDef::type。图像、掩膜、热力图只给尺寸，
// 像素走第 5 节的二进制格式。
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "api_json.h"
#include "oi/types.h"
#include "output_input.h"

namespace oi {
namespace station {

// 一个输出：{"type": ..., "value": ...}。double 的 NaN 和无穷大写成 null。
Json outputToJson(const Value& value);

// 一件的全部输出：{"<节点ID>.<端口名>": {"type": ..., "value": ...}, ...}，按给的顺序。
Json outputsToJson(const std::vector<std::pair<std::string, Value>>& outputs,
                   const OutputInputs* sources = nullptr);

// 测量列表的 value（第 6 节的 std::vector<Measurement>）。
Json measurementsJson(const std::vector<Measurement>& measurements);

// 给 MES 和 OPC UA 的一件，平铺成一层（docs/io-mes-http.md）。record 是记录编号，为 null 时不写；
// fields 是单件摘要（cycleFields），measurements 是 measurementsJson 的写法，几台相机的工位每项再加
// camera（在哪台相机的图上量的，说不清是哪台时为 null），texts 是 textJson 的数组。
Json pieceMessage(const std::string& device, const Json& record, const Json& fields,
                  Json measurements, Json texts);

// 一个文字输出（读码、OCR 读到的内容）：{"name": <输出名>, "value": <文字>}。
Json textJson(const std::string& name, const Json& value);

// 图像的尺寸：{"width", "height", "channels", "depth"}，depth 为 "u8"、"u16"、"f32"。
Json imageSizeJson(const Image& image);

// "u8"、"u16"、"f32"。
const char* depthName(PixelDepth depth);

}  // namespace station
}  // namespace oi
