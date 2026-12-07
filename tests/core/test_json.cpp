// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 核心内部 JSON 解析器（core/src/json.h）的测试。退出码 = 失败的检查数。
#include <cstdint>
#include <iostream>
#include <string>

#include "json.h"

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

void testJsonValues() {
    oi::json::Value v;
    const std::string text =
        R"({"a": 1, "b": -2.5e1, "c": [true, false, null], "d": {"e": "x"}, "big": 9223372036854775808})";
    CHECK(oi::json::parse(text, &v).ok());
    CHECK(v.isObject() && v.asObject().size() == 5);
    CHECK(v.find("a")->isInt() && v.find("a")->asInt() == 1);
    CHECK(v.find("b")->type() == oi::json::Value::Type::kDouble &&
          v.find("b")->asDouble() == -25.0);
    CHECK(v.find("c")->asArray().size() == 3 && v.find("c")->asArray()[2].isNull());
    CHECK(v.find("d")->find("e")->asString() == "x");
    CHECK(v.find("d")->line() == 1 && v.find("d")->column() == 54);
    CHECK(v.find("big")->type() == oi::json::Value::Type::kDouble);  // 超出 int64
    CHECK(v.find("missing") == nullptr);

    CHECK(oi::json::parse("9223372036854775807", &v).ok() && v.asInt() == INT64_MAX);
    CHECK(oi::json::parse("-0", &v).ok() && v.isInt() && v.asInt() == 0);
    CHECK(oi::json::parse("1e3", &v).ok() && v.asDouble() == 1000.0);
    CHECK(oi::json::parse("\xEF\xBB\xBF{}", &v).ok() && v.isObject());  // 带 BOM

    // 转义、代理对和原样的中文。
    CHECK(oi::json::parse(R"("\u4e2d\u6587 \ud83d\ude00 \"q\" \\ \/ \n 中文")", &v).ok());
    CHECK(v.asString() == "\xE4\xB8\xAD\xE6\x96\x87 \xF0\x9F\x98\x80 \"q\" \\ / \n 中文");
}

void testJsonErrors() {
    oi::json::Value v;
    auto error = [&](const std::string& text) {
        const oi::Status st = oi::json::parse(text, &v);
        CHECK(!st.ok());
        return st.message();
    };
    CHECK(contains(error("{\n  \"a\": 1,\n  \"b\" 2\n}"), "line 3, column 7: expected ':'"));
    CHECK(contains(error("{\"名称\": x}"), "line 1, column 8"));  // 列按字符计
    CHECK(contains(error("[1, 2,]"), "trailing commas"));
    CHECK(contains(error("{\"a\": 1,}"), "trailing commas"));
    CHECK(contains(error("{\"a\": 1, \"a\": 2}"), "duplicate key \"a\""));
    CHECK(contains(error("{} x"), "after the JSON value"));
    CHECK(contains(error(""), "unexpected end of input"));
    CHECK(contains(error("tru"), "invalid literal"));
    CHECK(contains(error("01"), "leading zeros"));
    CHECK(contains(error("1."), "after '.'"));
    CHECK(!oi::json::parse(".5", &v).ok());
    CHECK(!oi::json::parse("-", &v).ok());
    CHECK(contains(error("1e"), "exponent"));
    CHECK(contains(error("1e999"), "out of range"));
    CHECK(contains(error("\"a\tb\""), "control characters"));
    CHECK(contains(error("\"\\x\""), "invalid escape"));
    CHECK(contains(error("\"\\ud83d\""), "unpaired surrogate"));
    CHECK(contains(error("\"\xC3\x28\""), "invalid UTF-8"));
    CHECK(contains(error("\"\xC0\xAF\""), "invalid UTF-8"));      // 过长编码
    CHECK(contains(error("\"\xED\xA0\x80\""), "invalid UTF-8"));  // 代理区
    CHECK(contains(error("\"abc"), "unterminated string"));
    CHECK(contains(error(std::string(200, '[')), "nesting"));
}

}  // namespace

int main() {
    testJsonValues();
    testJsonErrors();
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
