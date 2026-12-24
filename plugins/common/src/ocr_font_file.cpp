// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/ocr_font_file.h"

#include <cmath>
#include <nlohmann/json.hpp>
#include <utility>

#include "oi/charset.h"

namespace oi {
namespace {

using Json = nlohmann::json;

constexpr char kFormat[] = "openinspect.ocr_font";

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// 一个看得见的字。
bool isOneCharacter(const std::string& text) {
    std::vector<std::string> chars;
    if (!splitUtf8(text, &chars) || chars.size() != 1) return false;
    const auto lead = static_cast<unsigned char>(text[0]);
    return lead > 0x20 && lead != 0x7F;
}

bool readPixels(const Json& item, OcrGlyph* out) {
    const auto rows = item.find("pixels");
    if (rows == item.end() || !rows->is_array() || rows->size() != std::size_t{kOcrGlyphHeight}) {
        return false;
    }
    std::size_t next = 0;
    for (const Json& row : *rows) {
        const auto* digits = row.get_ptr<const std::string*>();
        if (digits == nullptr || digits->size() != std::size_t{kOcrGlyphWidth}) return false;
        for (const char c : *digits) {
            const int value = hexValue(c);
            if (value < 0) return false;
            out->pixels[next++] = static_cast<std::uint8_t>(value);
        }
    }
    return true;
}

bool readNumber(const Json& item, const char* key, double lo, double hi, double* out) {
    const auto it = item.find(key);
    if (it == item.end() || !it->is_number()) return false;
    *out = it->get<double>();
    return std::isfinite(*out) && *out >= lo && *out <= hi;
}

// 返回哪里不对，没有不对时是空的。
std::string readGlyph(const Json& item, OcrGlyph* out) {
    if (!item.is_object()) return "is not an object";
    const auto text = item.find("char");
    if (text == item.end() || !text->is_string()) return "has no char";
    out->text = text->get<std::string>();
    if (!isOneCharacter(out->text)) return "char must be one visible character";
    if (!readPixels(item, out)) return "pixels must be 28 rows of 20 lowercase hex digits";
    if (!readNumber(item, "aspect", 0.001, 1000.0, &out->aspect)) {
        return "aspect must be a number in [0.001, 1000]";
    }
    if (!readNumber(item, "top", -10.0, 10.0, &out->top) ||
        !readNumber(item, "bottom", -10.0, 10.0, &out->bottom) || out->bottom <= out->top) {
        return "top and bottom must be numbers in [-10, 10] with bottom below top";
    }
    return {};
}

double rounded(double v) { return std::round(v * 1000.0) / 1000.0; }

Status invalid(std::string message) { return {StatusCode::kInvalidArgument, std::move(message)}; }

}  // namespace

Status parseOcrFont(const std::string& text, std::vector<OcrGlyph>* out) {
    out->clear();
    const Json font = Json::parse(text, nullptr, false);
    if (font.is_discarded() || !font.is_object()) return invalid("is not a JSON object");
    const auto format = font.find("format");
    if (format == font.end() || *format != kFormat) {
        return invalid(std::string("format is not ") + kFormat);
    }
    const auto version = font.find("version");
    if (version == font.end() || *version != 1) {
        return invalid("only version 1 font files can be read");
    }
    const auto glyphs = font.find("glyphs");
    if (glyphs == font.end() || !glyphs->is_array()) return invalid("glyphs is missing");
    if (glyphs->size() > kMaxOcrGlyphs) {
        return invalid("has more than " + std::to_string(kMaxOcrGlyphs) + " glyphs");
    }
    out->reserve(glyphs->size());
    for (const Json& item : *glyphs) {
        OcrGlyph glyph;
        const std::string problem = readGlyph(item, &glyph);
        if (!problem.empty()) {
            return invalid("glyphs[" + std::to_string(out->size()) + "] " + problem);
        }
        out->push_back(std::move(glyph));
    }
    return Status::Ok();
}

std::string ocrGlyphToJson(const OcrGlyph& glyph) {
    Json rows = Json::array();
    for (int y = 0; y < kOcrGlyphHeight; ++y) {
        std::string row;
        for (int x = 0; x < kOcrGlyphWidth; ++x) {
            row +=
                "0123456789abcdef"[glyph.pixels[static_cast<std::size_t>(y * kOcrGlyphWidth + x)] &
                                   15];
        }
        rows.push_back(std::move(row));
    }
    return Json{{"char", glyph.text},
                {"pixels", std::move(rows)},
                {"aspect", rounded(glyph.aspect)},
                {"top", rounded(glyph.top)},
                {"bottom", rounded(glyph.bottom)}}
        .dump(-1, ' ', false, Json::error_handler_t::replace);
}

}  // namespace oi
