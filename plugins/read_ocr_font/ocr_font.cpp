// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "ocr_font.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>
#include <utility>

#include "oi/ocr_font_file.h"

namespace oi_read_ocr_font {
namespace {

static_assert(kGlyphWidth == oi::kOcrGlyphWidth && kGlyphHeight == oi::kOcrGlyphHeight);

constexpr std::uintmax_t kMaxFileBytes = 64u << 20;

std::size_t pixelIndex(int x, int y) { return static_cast<std::size_t>(y * kGlyphWidth + x); }

}  // namespace

oi::Status loadFont(const std::string& path, OcrFont* out) {
    out->samples.clear();
    const std::filesystem::path file = std::filesystem::u8path(path);
    std::error_code ec;
    const std::uintmax_t bytes = std::filesystem::file_size(file, ec);
    if (ec) return {oi::StatusCode::kNotFound, "cannot read the font file " + path};
    if (bytes > kMaxFileBytes) {
        return {oi::StatusCode::kInvalidArgument, path + ": the font file is too large"};
    }
    std::ifstream in(file, std::ios::binary);
    std::ostringstream content;
    content << in.rdbuf();
    if (!in) return {oi::StatusCode::kNotFound, "cannot read the font file " + path};

    std::vector<oi::OcrGlyph> glyphs;
    const oi::Status st = oi::parseOcrFont(content.str(), &glyphs);
    if (!st.ok()) return {st.code(), path + ": " + st.message()};
    for (oi::OcrGlyph& g : glyphs) {
        FontSample sample;
        sample.text = std::move(g.text);
        sample.glyph.aspect = g.aspect;
        sample.glyph.top = g.top;
        sample.glyph.bottom = g.bottom;
        sample.glyph.pixels.create(kGlyphHeight, kGlyphWidth, CV_8U);
        for (int y = 0; y < kGlyphHeight; ++y) {
            for (int x = 0; x < kGlyphWidth; ++x) {
                sample.glyph.pixels.at<std::uint8_t>(y, x) =
                    static_cast<std::uint8_t>(g.pixels[pixelIndex(x, y)] * 17);
            }
        }
        sample.feature = describeGlyph(sample.glyph.pixels, true);
        out->samples.push_back(std::move(sample));
    }
    return oi::Status::Ok();
}

std::string glyphToJson(const std::string& text, const Glyph& glyph) {
    oi::OcrGlyph g;
    g.text = text;
    g.aspect = glyph.aspect;
    g.top = glyph.top;
    g.bottom = glyph.bottom;
    for (int y = 0; y < kGlyphHeight; ++y) {
        for (int x = 0; x < kGlyphWidth; ++x) {
            g.pixels[pixelIndex(x, y)] =
                static_cast<std::uint8_t>(glyph.pixels.at<std::uint8_t>(y, x) / 17);
        }
    }
    return oi::ocrGlyphToJson(g);
}

}  // namespace oi_read_ocr_font
