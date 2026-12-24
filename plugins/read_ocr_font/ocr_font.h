// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 教过的字，从字模文件（oi/ocr_font_file.h）读来，算好比较用的特征。
#pragma once

#include <string>
#include <vector>

#include "glyph.h"
#include "oi/status.h"

namespace oi_read_ocr_font {

// 教过的一个字。同一个字可以教几次，留几个样子。
struct FontSample {
    std::string text;  // 一个字，UTF-8
    Glyph glyph;
    GlyphFeature feature;
};

struct OcrFont {
    std::vector<FontSample> samples;
};

// path 是 UTF-8。
oi::Status loadFont(const std::string& path, OcrFont* out);

// 字模文件里 glyphs 的一项。
std::string glyphToJson(const std::string& text, const Glyph& glyph);

}  // namespace oi_read_ocr_font
