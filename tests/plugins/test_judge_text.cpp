// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// judge.text 的测试：先查文字规则（text_rule.h），再查算子的各项判定和参数。
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "oi/platform.h"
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

// 取出的日期是第几天（从 1970-01-01 起），只写到月的是当月第一天；没有是 -1。
std::int64_t dayOf(const std::string& format, const std::string& text, bool ignore_case = false) {
    oi::TextRule rule;
    CHECK(oi::TextRule::make("date", format, false, ignore_case, &rule).ok());
    CHECK(rule.isDate());
    oi::DateSpan date;
    const std::u32string normalized = rule.normalize(text);
    const bool found = rule.findDate(normalized, &date);
    CHECK(rule.matches(normalized) == found);
    return found ? date.first : -1;
}

void testDate() {
    CHECK(dayOf("YYYY-MM-DD", "2026-12-24") == 20811 && dayOf("YYYYMMDD", "20000101") == 10957);
    CHECK(dayOf("YY.MM.DD", "26.12.24") == 20811 && dayOf("DDMMYY", "241226") == 20811);
    CHECK(dayOf("YYYY年MM月DD日", "生产日期：2026年12月24日 A班") == 20811);
    CHECK(dayOf("YYYY-MM-DD", "2026/12/24") == -1 && dayOf("YYYY-MM-DD", "") == -1);

    // 日历上没有的日子不算。
    CHECK(dayOf("YYYYMMDD", "20280229") == 21243 && dayOf("YYYYMMDD", "20270229") == -1);
    CHECK(dayOf("YYYYMMDD", "20261301") == -1 && dayOf("YYYYMMDD", "20260431") == -1);
    CHECK(dayOf("YYYYMMDD", "20260400") == -1 && dayOf("YYYYMMDD", "20260015") == -1);

    // 前后可以有别的字；数字连在一起时跳过对不上日历的开头。
    CHECK(dayOf("YYYYMMDD", "LOT-B20261224007") == 20811);
    CHECK(dayOf("YYYYMMDD", "1120261224") == 20811);
    // 前面写上字，就分得清是哪个日期。
    const std::string both = "MFG 2026/12/24 EXP 2028/02/29";
    CHECK(dayOf("YYYY/MM/DD", both) == 20811 && dayOf("EXP YYYY/MM/DD", both) == 21243);
    // 空格不算；不分大小写只管照字面的字，YYYY、MM、DD 总是年月日。
    CHECK(dayOf("EXP YYYY/MM/DD", "EXP2028/ 02/29") == 21243);
    CHECK(dayOf("EXP YYYYMMDD", "exp 20280229") == -1);
    CHECK(dayOf("EXP YYYYMMDD", "exp 20280229", true) == 21243);
    CHECK(dayOf("MF\\D YYYYMMDD", "MFD 20280229") == 21243);

    // 没写日：整个月。
    oi::TextRule month;
    oi::DateSpan date;
    CHECK(oi::TextRule::make("date", "YYYY/MM", false, false, &month).ok());
    CHECK(month.findDate(month.normalize("EXP 2027/12"), &date));
    CHECK(date.first == 21153 && date.last == 21183);
    CHECK(month.findDate(month.normalize("2028/02"), &date) && date.last == 21243);

    CHECK(!accepted("date", "") && !accepted("date", "YYYY") && !accepted("date", "MM/DD"));
    CHECK(!accepted("date", "YYYYMMDDDD") && !accepted("date", "YYYY YYMMDD"));
    CHECK(!accepted("date", "YYYYMMDD\\") && !accepted("date", "yyyymmdd"));

    // 别的规则没有日期。
    oi::TextRule equals;
    CHECK(oi::TextRule::make("equals", "20261224", false, false, &equals).ok());
    CHECK(!equals.isDate() && !equals.findDate(U"20261224", &date));
}

void testToday() {
    // 和 UTC 的日期最多差一天；东边不会比西边早。
    const std::int64_t utc = std::time(nullptr) / 86400;
    CHECK(std::abs(oi::localToday() - utc) <= 1);
#if !defined(_WIN32)
    // Windows 上改环境变量不会马上改时区，只在别的平台上试。UTC-14 是比 UTC 早 14 小时的地方。
    CHECK(oi::setEnvironmentVariable("TZ", "UTC+12").ok());
    const std::int64_t west = oi::localToday();
    CHECK(oi::setEnvironmentVariable("TZ", "UTC-14").ok());
    CHECK(oi::localToday() > west);
    CHECK(oi::setEnvironmentVariable("TZ", "UTC0").ok());
#endif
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
    CHECK(m != nullptr && m->size() == 7);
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

// 离今天 days 天的日期，YYYY-MM-DD。
std::string dateText(std::int64_t days) {
    const std::int64_t z = oi::localToday() + days + 719468;
    const std::int64_t era = z / 146097, day_of_era = z % 146097;
    const std::int64_t year_of_era =
        (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    const std::int64_t day_of_year =
        day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    const std::int64_t mp = (5 * day_of_year + 2) / 153;
    const std::int64_t day = day_of_year - (153 * mp + 2) / 5 + 1;
    const std::int64_t month = mp < 10 ? mp + 3 : mp - 9;
    const std::int64_t year = year_of_era + era * 400 + (month <= 2 ? 1 : 0);
    const auto two = [](std::int64_t v) { return (v < 10 ? "0" : "") + std::to_string(v); };
    return std::to_string(year) + "-" + two(month) + "-" + two(day);
}

void testDateRule(oi::IOperator& op) {
    // 有效期：今天和以后的都行。写日期和判定之间可能刚好过零点，天数差一天也算对。
    const auto near = [](double value, double expected) { return std::abs(value - expected) <= 1; };
    oi::Params expiry = {{"rule", std::string("date")},
                         {"expected", std::string("EXP YYYY-MM-DD")},
                         {"min_days", std::int64_t{0}}};
    const Judged fresh = judge(op, expiry, {text("EXP " + dateText(30))});
    CHECK(fresh.ok() && near(fresh.at("days").value, 30) && fresh.at("days").lower == 0.0);
    CHECK(fresh.verdict("days") == Verdict::kPass && std::isinf(fresh.at("days").upper));
    const Judged expired = judge(op, expiry, {text("EXP " + dateText(-30))});
    CHECK(near(expired.at("days").value, -30) && expired.verdict("days") == Verdict::kFail);
    CHECK(expired.verdict("matched") == Verdict::kFail);
    // 没有日期：matched 判 NG，天数没有可判的。
    const Judged missing = judge(op, expiry, {text("LOT A1")});
    CHECK(missing.verdict("matched") == Verdict::kFail && std::isnan(missing.at("days").value));
    CHECK(missing.verdict("days") == Verdict::kUnknown);

    // 图上还有别的行：有一条对就行，报对的那条；每一条都要对时报不对的那条。
    const std::vector<oi::Detection> lines = {text("LOT A1"), text("EXP " + dateText(-30)),
                                              text("EXP " + dateText(30))};
    CHECK(near(judge(op, expiry, lines).at("days").value, -30));
    expiry["scope"] = std::string("any");
    const Judged any = judge(op, expiry, lines);
    CHECK(any.ok() && near(any.at("days").value, 30));

    // 生产日期：30 天以内，不能在今天以后。
    const oi::Params made = {{"rule", std::string("date")},
                             {"expected", std::string("YYYY-MM-DD")},
                             {"min_days", std::int64_t{-30}},
                             {"max_days", std::int64_t{0}}};
    CHECK(judge(op, made, {text(dateText(-10))}).ok());
    CHECK(!judge(op, made, {text(dateText(-40))}).ok());
    CHECK(!judge(op, made, {text(dateText(10))}).ok());

    // 只写到月：这个月里有一天合要求就行，所以本月的有效期、本月的生产日期都合格。
    const std::string this_month = dateText(0).substr(0, 7);
    oi::Params month = {{"rule", std::string("date")},
                        {"expected", std::string("YYYY-MM")},
                        {"min_days", std::int64_t{0}}};
    CHECK(judge(op, month, {text(this_month)}).at("days").value == 0.0);
    CHECK(judge(op, month, {text(this_month)}).ok());
    CHECK(!judge(op, month, {text(dateText(-40).substr(0, 7))}).ok());
    month["min_days"] = std::int64_t{-36500};
    month["max_days"] = std::int64_t{0};
    CHECK(judge(op, month, {text(this_month)}).ok());
    CHECK(!judge(op, month, {text(dateText(40).substr(0, 7))}).ok());

    // 默认不限天数：读得出真有的日期就行。别的规则不报天数。
    CHECK(judge(op, {{"rule", std::string("date")}, {"expected", std::string("YYYYMMDD")}},
                {text("19991231")})
              .ok());
    CHECK(judge(op, {}, {text(dateText(0))}).verdict("days") == Verdict::kUnknown);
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
    CHECK(rejects({{"rule", std::string("date")}, {"expected", std::string("today")}}));
    CHECK(rejects({{"min_days", std::int64_t{1}}, {"max_days", std::int64_t{0}}}));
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
    testDate();
    testToday();
    testBadUtf8();
    const auto op = reg.create("judge.text");
    testCountAndRule(*op);
    testDateRule(*op);
    testOtherChecks(*op);
    testErrors(reg);
    if (g_failures == 0) std::cout << "all judge.text tests passed\n";
    return g_failures;
}
