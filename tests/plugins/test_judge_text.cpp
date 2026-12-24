// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// judge.text 的测试：先查文字规则（text_rule.h），再查算子的各项判定和参数。
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "oi/plugin_loader.h"
#include "text_rule.h"

namespace {

using oi::Verdict;

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool follows(const std::string& kind, const std::string& expected, const std::string& text,
             bool ignore_spaces = false, bool ignore_case = false) {
    oi::TextRule rule;
    const oi::Status st = oi::TextRule::make(kind, expected, ignore_spaces, ignore_case, &rule);
    if (!st.ok()) std::cerr << "  " << kind << " " << expected << ": " << st.message() << "\n";
    CHECK(st.ok());
    return st.ok() && rule.matches(rule.normalize(text));
}

bool accepted(const std::string& kind, const std::string& expected) {
    oi::TextRule rule;
    return oi::TextRule::make(kind, expected, false, false, &rule).ok();
}

void testRules() {
    CHECK(follows("none", "", "anything") && follows("none", "", ""));
    CHECK(follows("equals", "OI-0036", "OI-0036"));
    CHECK(!follows("equals", "OI-0036", "OI-00361") && !follows("equals", "OI-0036", "OI-003"));
    CHECK(follows("contains", "0036", "OI-0036-A") && !follows("contains", "0037", "OI-0036-A"));
    CHECK(follows("starts_with", "OI-", "OI-0036") && !follows("starts_with", "OI-", "XOI-0036"));
    CHECK(!follows("starts_with", "OI-0036", "OI-"));
    CHECK(follows("ends_with", "-A", "OI-0036-A") && !follows("ends_with", "-A", "-B"));
    CHECK(!follows("ends_with", "long tail", "tail"));

    CHECK(!follows("equals", "OI 0036", "oi0036"));
    CHECK(follows("equals", "OI 0036", " oi00\t3 6\n", true, true));
    CHECK(!follows("equals", "OI 0036", "oi0036", true, false));
    CHECK(follows("equals", "批号 12", "批号　12", true));  // 全角空格
    // 汉字不受“不分大小写”影响。
    CHECK(follows("equals", "批号a", "批号A", false, true));

    CHECK(!accepted("equals", "") && !accepted("format", "") && !accepted("regex", ""));
    CHECK(!accepted("maybe", "x"));
}

void testFormat() {
    CHECK(follows("format", "OI-@@-####", "OI-ab-0036"));
    CHECK(!follows("format", "OI-@@-####", "OI-a1-0036"));
    CHECK(!follows("format", "OI-@@-####", "OI-ab-003x"));
    CHECK(!follows("format", "OI-@@-####", "OI-ab-00361"));  // 整段都要合格式
    CHECK(!follows("format", "OI-@@-####", "XOI-ab-0036"));
    CHECK(follows("format", "??:#", "批号:1"));  // 一个汉字算一个字
    CHECK(!follows("format", "?:#", "批号:1"));
    CHECK(follows("format", "\\#\\@\\?\\\\#", "#@?\\7") && !follows("format", "\\#", "7"));
    CHECK(follows("format", "lot-@##", "LOT-X12", false, true));
    CHECK(!follows("format", "@", "é") && !follows("format", "#", "３"));  // 只认英文字母和半角数字
    CHECK(!accepted("format", "OI-\\"));
}

void testRegex() {
    CHECK(follows("regex", "OI-(DM|QR)-\\d{4}", "OI-QR-0036"));
    CHECK(!follows("regex", "OI-(DM|QR)-\\d{4}", "OI-QR-0036-A"));  // 整段都要合
    CHECK(follows("regex", "批.\\d", "批号1") && !follows("regex", "批.\\d", "批号码1"));
    CHECK(follows("regex", "[一-龥]{2}", "合格") && !follows("regex", "[一-龥]{2}", "ab"));
    CHECK(!follows("regex", "oi-\\d+", "OI-36") &&
          follows("regex", "oi-\\d+", "OI-36", false, true));
    CHECK(follows("regex", "OI\\d+", "OI 36", true));
    CHECK(!accepted("regex", "OI-(\\d+"));
    // 二维码最多放几千个字。
    CHECK(follows("regex", "[A-Z0-9]+", std::string(4000, 'A')));
    CHECK(!follows("regex", "[A-Z0-9]+", std::string(4000, 'A') + "!"));
}

void testBadUtf8() {
    oi::TextRule rule;
    CHECK(oi::TextRule::make("none", "", false, false, &rule).ok());
    CHECK(rule.normalize("批号\xF0\x9F\x98\x80").size() == 3);  // 四个字节的字算一个
    CHECK(rule.normalize("a\xFF"
                         "b")
              .size() == 3);
    CHECK(rule.normalize("a\xE6\x89").size() == 3);  // 字没写完
    CHECK(rule.normalize("\xC3(").size() == 2);
}

oi::Detection text(const std::string& content, float confidence = 1.0f) {
    oi::Detection d;
    d.text = content;
    d.confidence = confidence;
    return d;
}

struct Judged {
    std::vector<oi::Measurement> all;

    const oi::Measurement& at(const std::string& name) const {
        static const oi::Measurement none;
        for (const auto& m : all) {
            if (m.name == name) return m;
        }
        CHECK(false);
        return none;
    }
    Verdict verdict(const std::string& name) const { return at(name).verdict; }
    // 总判定：有一项不合格就是 NG。
    bool ok() const {
        for (const auto& m : all) {
            if (m.verdict == Verdict::kFail) return false;
        }
        return true;
    }
};

Judged judge(oi::IOperator& op, const oi::Params& params, const std::vector<oi::Detection>& items) {
    const oi::Status init = op.init(params);
    if (!init.ok()) std::cerr << "  " << init.message() << "\n";
    CHECK(init.ok());
    oi::Context ctx;
    ctx.set("d", items);
    CHECK(op.run(ctx, {"d"}, {"m"}).ok());
    const auto* m = ctx.get<std::vector<oi::Measurement>>("m");
    CHECK(m != nullptr && m->size() == 6);
    return m != nullptr ? Judged{*m} : Judged{};
}

void testCountAndRule(oi::IOperator& op) {
    // 默认：读到就行，读不到 NG。
    const Judged none = judge(op, {}, {});
    CHECK(none.at("count").value == 0.0 && none.verdict("count") == Verdict::kFail);
    CHECK(none.verdict("matched") == Verdict::kUnknown && std::isnan(none.at("shortest").value));
    const Judged one = judge(op, {}, {text("OI-0036")});
    CHECK(one.ok() && one.verdict("count") == Verdict::kPass);
    CHECK(one.at("shortest").value == 7.0 && one.verdict("shortest") == Verdict::kUnknown);

    const oi::Params range = {{"min_count", std::int64_t{2}}, {"max_count", std::int64_t{2}}};
    CHECK(!judge(op, range, {text("a")}).ok());
    CHECK(judge(op, range, {text("a"), text("b")}).ok());
    CHECK(!judge(op, range, {text("a"), text("b"), text("c")}).ok());

    oi::Params rule = {{"rule", std::string("starts_with")}, {"expected", std::string("OI-")}};
    const std::vector<oi::Detection> mixed = {text("OI-1"), text("LOT-2")};
    const Judged all = judge(op, rule, mixed);
    CHECK(all.at("matched").value == 1.0 && all.at("matched").lower == 2.0);
    CHECK(all.verdict("matched") == Verdict::kFail);
    rule["scope"] = std::string("any");
    CHECK(judge(op, rule, mixed).verdict("matched") == Verdict::kPass);
    CHECK(!judge(op, rule, {text("LOT-1")}).ok());
    // 允许一条都没有时，“每一条都对”没有可判的，结论未知；“至少一条对”还是没做到。
    rule["min_count"] = std::int64_t{0};
    CHECK(judge(op, rule, {}).verdict("matched") == Verdict::kFail);
    rule["scope"] = std::string("all");
    CHECK(judge(op, rule, {}).verdict("matched") == Verdict::kUnknown);
    CHECK(judge(op, rule, {}).ok());
}

void testOtherChecks(oi::IOperator& op) {
    const oi::Params length = {{"min_length", std::int64_t{2}}, {"max_length", std::int64_t{4}}};
    CHECK(judge(op, length, {text("批号"), text("AB12")}).ok());
    CHECK(judge(op, length, {text("批"), text("AB12")}).verdict("shortest") == Verdict::kFail);
    CHECK(judge(op, length, {text("批号"), text("AB123")}).verdict("longest") == Verdict::kFail);
    // 没读到东西由 count 判，不在每一项上都报。
    const Judged none = judge(op, length, {});
    CHECK(none.verdict("shortest") == Verdict::kUnknown);
    CHECK(none.verdict("longest") == Verdict::kUnknown && !none.ok());

    const oi::Params sure = {{"min_confidence", 0.5}};
    const Judged weak = judge(op, sure, {text("a", 0.9f), text("b", 0.25f)});
    CHECK(weak.at("min_confidence").value == 0.25);
    CHECK(weak.verdict("min_confidence") == Verdict::kFail);
    CHECK(judge(op, sure, {text("a", 0.9f)}).ok());

    oi::Params unique = {{"no_duplicates", true}};
    const std::vector<oi::Detection> twice = {text("A1"), text("a1"), text("A1")};
    const Judged repeated = judge(op, unique, twice);
    CHECK(repeated.at("repeated").value == 1.0);
    CHECK(repeated.verdict("repeated") == Verdict::kFail);
    unique["ignore_case"] = true;
    CHECK(judge(op, unique, twice).at("repeated").value == 2.0);
    CHECK(judge(op, unique, {text("A1"), text("A2")}).ok());
    CHECK(judge(op, {}, twice).verdict("repeated") == Verdict::kUnknown);
    CHECK(judge(op, unique, {}).verdict("repeated") == Verdict::kUnknown);
}

void testErrors(const oi::Registry& reg) {
    const auto rejects = [&](const oi::Params& params) {
        return !reg.create("judge.text")->init(params).ok();
    };
    CHECK(rejects({{"rule", std::string("equals")}}));  // 没填对照内容
    CHECK(rejects({{"rule", std::string("regex")}, {"expected", std::string("(")}}));
    CHECK(rejects({{"scope", std::string("most")}}));
    CHECK(rejects({{"min_count", std::int64_t{3}}, {"max_count", std::int64_t{2}}}));
    CHECK(rejects({{"min_length", std::int64_t{3}}, {"max_length", std::int64_t{2}}}));
    CHECK(rejects({{"min_confidence", 1.5}}));
    CHECK(rejects({{"expected", std::int64_t{5}}}));

    auto op = reg.create("judge.text");
    oi::Context ctx;
    CHECK(op->run(ctx, {"d"}, {"m"}).code() == oi::StatusCode::kFailedPrecondition);
    CHECK(op->init({}).ok());
    CHECK(op->run(ctx, {"d"}, {"m"}).code() == oi::StatusCode::kNotFound);
    ctx.set("d", std::vector<oi::Detection>{});
    CHECK(!op->run(ctx, {"d"}, {}).ok());
}

}  // namespace

int main() {
    oi::Registry reg;
    oi::PluginLoader loader;
    const oi::Status st = loader.load(OI_JUDGE_TEXT_PLUGIN_PATH, reg);
    if (!st.ok()) {
        std::cerr << st.message() << "\n";
        return 1;
    }
    testRules();
    testFormat();
    testRegex();
    testBadUtf8();
    const auto op = reg.create("judge.text");
    testCountAndRule(*op);
    testOtherChecks(*op);
    testErrors(reg);
    if (g_failures == 0) std::cout << "all judge.text tests passed\n";
    return g_failures;
}
