// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 字模文件的读写（oi/ocr_font_file.h，任务 037）的测试。退出码 = 失败的检查数。
#include <cstddef>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "oi/ocr_font_file.h"

namespace {

int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

std::string fontText(const std::string& glyphs) {
    return R"({"format":"openinspect.ocr_font","version":1,"name":"t","glyphs":)" + glyphs + "}";
}

// 28 行。
std::string pixelRows() {
    std::string rows;
    for (int i = 0; i < 28; ++i) {
        rows += std::string(i > 0 ? "," : "") + R"("00000000ffff00000000")";
    }
    return rows;
}

std::string glyphText(const std::string& c, const std::string& pixels = pixelRows(),
                      const std::string& rest = R"("aspect":0.3,"top":0,"bottom":1)") {
    return R"({"char":)" + c + R"(,"pixels":[)" + pixels + "]," + rest + "}";
}

// 读不了时的说明，读得了时是空的。
std::string problem(const std::string& text) {
    std::vector<oi::OcrGlyph> glyphs;
    const oi::Status st = oi::parseOcrFont(text, &glyphs);
    CHECK(st.ok() || st.code() == oi::StatusCode::kInvalidArgument);
    return st.ok() ? std::string() : st.message();
}

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

void testRoundTrip() {
    oi::OcrGlyph glyph;
    glyph.text = "字";
    for (std::size_t i = 0; i < glyph.pixels.size(); ++i) {
        glyph.pixels[i] = static_cast<std::uint8_t>((i * 7) % 16);
    }
    glyph.aspect = 0.725;
    glyph.top = -0.125;
    glyph.bottom = 1.25;
    oi::OcrGlyph quote;
    quote.text = "\"";
    std::vector<oi::OcrGlyph> read;
    const std::string both =
        "[" + oi::ocrGlyphToJson(glyph) + "," + oi::ocrGlyphToJson(quote) + "]";
    CHECK(oi::parseOcrFont(fontText(both), &read).ok());
    CHECK(read.size() == 2);
    if (read.size() != 2) return;
    CHECK(read[0].text == "字" && read[0].pixels == glyph.pixels);
    CHECK(read[0].aspect == 0.725 && read[0].top == -0.125 && read[0].bottom == 1.25);
    CHECK(read[1].text == "\"");
}

void testAccepts() {
    CHECK(problem(fontText("[]")).empty());
    CHECK(problem(fontText("[" + glyphText(R"("1")") + "]")).empty());
    // 不认识的字段不管。
    CHECK(problem(fontText("[" +
                           glyphText(R"("é")", pixelRows(),
                                     R"("aspect":1,"top":0,"bottom":1,"note":"x")") +
                           "]"))
              .empty());
}

void testRejectsFiles() {
    CHECK(contains(problem("hello"), "not a JSON object"));
    CHECK(contains(problem(""), "not a JSON object"));
    CHECK(contains(problem("[]"), "not a JSON object"));
    CHECK(contains(problem(R"({"format":"openinspect.flow"})"), "format"));
    CHECK(contains(problem(R"({"version":1,"glyphs":[]})"), "format"));
    CHECK(contains(problem(R"({"format":"openinspect.ocr_font","version":2})"), "version 1"));
    CHECK(contains(problem(R"({"format":"openinspect.ocr_font","glyphs":[]})"), "version 1"));
    CHECK(contains(problem(R"({"format":"openinspect.ocr_font","version":1})"), "glyphs"));

    std::string many = "[0";
    for (std::size_t i = 0; i < oi::kMaxOcrGlyphs; ++i) many += ",0";
    CHECK(contains(problem(fontText(many + "]")), "more than 5000"));
}

void testRejectsGlyphs() {
    const std::string rows = pixelRows();
    const std::string one = R"("1")";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"7", "object"},
        {R"({"pixels":[]})", "char"},
        {glyphText("1"), "char"},
        {glyphText(R"("12")"), "char"},
        {glyphText(R"("")"), "char"},
        {glyphText(R"(" ")"), "char"},
        {glyphText(R"("\n")"), "char"},
        {glyphText(R"("\u007f")"), "char"},
        {R"({"char":"1"})", "pixels"},
        {glyphText(one, rows + R"(,"00000000ffff00000000")"), "pixels"},
        {glyphText(one, R"("0")"), "pixels"},
        {glyphText(one, "1"), "pixels"},
        {glyphText(one, std::string(rows).replace(1, 1, "g")), "pixels"},
        {glyphText(one, std::string(rows).replace(1, 1, "F")), "pixels"},
        {glyphText(one, std::string(rows).replace(1, 1, "")), "pixels"},
        {glyphText(one, rows, R"("aspect":0,"top":0,"bottom":1)"), "aspect"},
        {glyphText(one, rows, R"("top":0,"bottom":1)"), "aspect"},
        {glyphText(one, rows, R"("aspect":1,"top":1,"bottom":1)"), "bottom"},
        {glyphText(one, rows, R"("aspect":1,"top":"0","bottom":1)"), "top"},
        {glyphText(one, rows, R"("aspect":1,"top":0,"bottom":11)"), "bottom"},
        {glyphText(one, rows, R"("aspect":1)"), "top"},
    };
    for (const auto& [glyph, wanted] : cases) {
        // 说清楚是第几个。
        const std::string text = problem(fontText("[" + glyphText(one) + "," + glyph + "]"));
        if (!contains(text, "glyphs[1]") || !contains(text, wanted)) {
            ++g_failures;
            std::cerr << glyph << ": got \"" << text << "\", wanted " << wanted << "\n";
        }
    }
}

}  // namespace

int main() {
    testRoundTrip();
    testAccepts();
    testRejectsFiles();
    testRejectsGlyphs();
    if (g_failures == 0) std::cout << "all tests passed\n";
    return g_failures;
}
