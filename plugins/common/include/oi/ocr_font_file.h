// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 字模文件：教过的字，format 是 openinspect.ocr_font 的 JSON（docs/api/service-api.md 3.28）。
// read.ocr_font 读它，检测服务存之前用同样的代码检查。
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "oi/status.h"

namespace oi {

constexpr int kOcrGlyphWidth = 20;
constexpr int kOcrGlyphHeight = 28;
constexpr std::size_t kMaxOcrGlyphs = 5000;

// 教过的一个样子。
struct OcrGlyph {
    std::string text;  // 一个字，UTF-8
    // 逐行，0 是背景，15 是笔画。
    std::array<std::uint8_t, std::size_t{kOcrGlyphWidth} * kOcrGlyphHeight> pixels{};
    double aspect = 1.0;  // 外接框的宽 ÷ 高
    // 外接框的上下边在行里的位置：0 是大写字母的顶，1 是底。
    double top = 0.0;
    double bottom = 1.0;
};

// text 是整个文件的内容。不合格式时返回 kInvalidArgument，说明是第几个字的哪里不对，*out 不定。
Status parseOcrFont(const std::string& text, std::vector<OcrGlyph>* out);

// 字模文件里 glyphs 的一项，一行 JSON。
std::string ocrGlyphToJson(const OcrGlyph& glyph);

}  // namespace oi
