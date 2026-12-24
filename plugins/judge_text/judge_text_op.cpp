// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// judge.text：按读到的内容判 OK/NG，读码（read.code）和读文字（read.ocr）共用。
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "oi/op_params.h"
#include "oi/plugin_api.h"
#include "text_rule.h"

namespace {

using oi::Measurement;
using oi::StatusCode;
using oi::Verdict;

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kUnlimited = std::numeric_limits<double>::infinity();
constexpr std::int64_t kMaxCount = 100000;
constexpr std::int64_t kMaxDays = 36500;  // 约一百年，当作不限

class JudgeText : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "judge.text";
        i.label = "内容判定";
        i.version = "0.2.0";
        i.license = "Apache-2.0";
        i.summary =
            "Judge the texts read by read.code or read.ocr: how many there are, whether they "
            "follow a rule or have a date close enough to today, their length, the lowest "
            "confidence and duplicates. Lengths count characters, not bytes. Checks that are off "
            "have an unknown verdict.";
        i.inputs = {{"detections", "std::vector<Detection>", "读到的内容"}};
        i.outputs = {{"measurements", "std::vector<Measurement>", "测量值"}};
        const std::vector<oi::ParamChoice> rules = {
            {"none", "不判内容"},    {"equals", "等于"},
            {"contains", "包含"},    {"starts_with", "开头是"},
            {"ends_with", "结尾是"}, {"format", "格式（# 数字，@ 字母，? 任意字）"},
            {"regex", "正则表达式"}, {"date", "日期（YYYY 或 YY 年，MM 月，DD 日）"}};
        const std::vector<oi::ParamChoice> scopes = {{"all", "每一条都要对"},
                                                     {"any", "有一条对就行"}};
        const double most = static_cast<double>(kMaxCount);
        const double max_days = static_cast<double>(kMaxDays);
        i.params = {
            {"rule", "How each text is compared with expected; format and regex cover all of it",
             std::string("none"), 0.0, 0.0, "内容要求", "", rules},
            {"expected",
             "Text for the rule. In a format # is a digit, @ a letter, ? any character and a "
             "backslash makes the next character literal, e.g. OI-@@-####. A date is found "
             "anywhere in the text, e.g. EXP YYYY/MM/DD; without DD it is the whole month, and "
             "spaces do not matter",
             std::string(), 0.0, 0.0, "对照内容"},
            {"scope", "Whether every text or at least one must follow the rule", std::string("all"),
             0.0, 0.0, "几条要对", "", scopes},
            {"min_days",
             "Earliest date accepted by the date rule, in days from today: 0 is today, negative "
             "is the past, -36500 for no limit",
             -kMaxDays, -max_days, max_days, "日期最早离今天几天（过去为负，-36500 不限）"},
            {"max_days",
             "Latest date accepted by the date rule, in days from today, 36500 for no limit",
             kMaxDays, -max_days, max_days, "日期最晚离今天几天（过去为负，36500 不限）"},
            {"min_count", "Minimum number of texts", std::int64_t{1}, 0.0, most, "至少读到几条"},
            {"max_count", "Maximum number of texts, -1 for no limit", std::int64_t{-1}, -1.0, most,
             "最多读到几条（-1 不限）"},
            {"min_length", "Minimum characters per text, 0 disables the check", std::int64_t{0},
             0.0, most, "最少几个字（0 不判）"},
            {"max_length", "Maximum characters per text, 0 disables the check", std::int64_t{0},
             0.0, most, "最多几个字（0 不判）"},
            {"min_confidence",
             "Minimum confidence of every text, 0 disables the check. For 2D codes it is the "
             "unused error correction, for barcodes always 1",
             0.0, 0.0, 1.0, "最低置信度（0 不判）"},
            {"no_duplicates", "Fail when two texts are the same", false, 0.0, 0.0, "不许有重复"},
            {"ignore_spaces", "Remove white space before comparing and counting characters", false,
             0.0, 0.0, "忽略空格"},
            {"ignore_case", "Compare A-Z and a-z as equal", false, 0.0, 0.0, "不分大小写"}};
        return i;
    }

    oi::Status init(const oi::Params& params) override {
        try {
            ready_ = false;
            const oi::Status st = load(params);
            ready_ = st.ok();
            return st;
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        try {
            if (!ready_) return {StatusCode::kFailedPrecondition, "judge.text is not initialized"};
            if (in.size() != 1 || out.size() != 1) {
                return {StatusCode::kInvalidArgument, "judge.text expects 1 input and 1 output"};
            }
            const auto* detections = ctx.get<std::vector<oi::Detection>>(in[0]);
            if (detections == nullptr) {
                return {StatusCode::kNotFound, "no detections at " + in[0]};
            }
            ctx.set(out[0], judge(*detections));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {StatusCode::kInternal, e.what()};
        }
    }

private:
    oi::Status load(const oi::Params& params) {
        std::string rule, expected, scope;
        bool ignore_spaces = false, ignore_case = false;
        std::int64_t min_days = 0, max_days = 0;
        oi::Status st = oi::readParam(params, "rule", "none", &rule);
        if (st.ok()) st = oi::readParam(params, "expected", "", &expected);
        if (st.ok()) st = oi::readParam(params, "scope", "all", &scope);
        if (st.ok()) {
            st = oi::readParam(params, "min_days", -kMaxDays, -kMaxDays, kMaxDays, &min_days);
        }
        if (st.ok()) {
            st = oi::readParam(params, "max_days", kMaxDays, -kMaxDays, kMaxDays, &max_days);
        }
        if (st.ok()) st = oi::readParam(params, "min_count", 1, 0, kMaxCount, &min_count_);
        if (st.ok()) st = oi::readParam(params, "max_count", -1, -1, kMaxCount, &max_count_);
        if (st.ok()) st = oi::readParam(params, "min_length", 0, 0, kMaxCount, &min_length_);
        if (st.ok()) st = oi::readParam(params, "max_length", 0, 0, kMaxCount, &max_length_);
        if (st.ok()) {
            st = oi::readParam(params, "min_confidence", 0.0, 0.0, 1.0, &min_confidence_);
        }
        if (st.ok()) st = oi::readParam(params, "no_duplicates", false, &no_duplicates_);
        if (st.ok()) st = oi::readParam(params, "ignore_spaces", false, &ignore_spaces);
        if (st.ok()) st = oi::readParam(params, "ignore_case", false, &ignore_case);
        if (!st.ok()) return st;
        if (max_days < min_days) return oi::paramError("max_days", "must be at least min_days");
        earliest_ = min_days == -kMaxDays ? -kUnlimited : static_cast<double>(min_days);
        latest_ = max_days == kMaxDays ? kUnlimited : static_cast<double>(max_days);
        if (max_count_ != -1 && max_count_ < min_count_) {
            return oi::paramError("max_count", "must be -1 or at least min_count");
        }
        if (max_length_ != 0 && max_length_ < min_length_) {
            return oi::paramError("max_length", "must be 0 or at least min_length");
        }
        if (scope != "all" && scope != "any") return oi::paramError("scope", "must be all or any");
        need_all_ = scope == "all";
        judge_rule_ = rule != "none";
        // 选了规则、还没填内容时直接说清楚是哪一项。
        if (judge_rule_ && expected.empty()) {
            return oi::paramError("expected", "is required by the rule");
        }
        st = oi::TextRule::make(rule, expected, ignore_spaces, ignore_case, &rule_);
        if (!st.ok()) return {st.code(), "rule: " + st.message()};
        return oi::Status::Ok();
    }

    // 日期离今天几天。只写到月的是一段：这一段里有合要求的，取合要求的里面离今天最近的；没有的取离要求最近的。
    double daysFromToday(const oi::DateSpan& date, std::int64_t today) const {
        const auto first = static_cast<double>(date.first - today);
        const auto last = static_cast<double>(date.last - today);
        const double nearest = std::clamp(0.0, first, last);
        if (nearest < earliest_) return std::min(last, earliest_);
        return std::max(first, std::min(nearest, latest_));
    }

    bool inDays(double days) const { return days >= earliest_ && days <= latest_; }

    std::vector<Measurement> judge(const std::vector<oi::Detection>& detections) const {
        const auto count = static_cast<double>(detections.size());
        double matched = 0.0, shortest = kNaN, longest = kNaN, lowest = kNaN;
        double days = kNaN;
        const std::int64_t today = rule_.isDate() ? oi::localToday() : 0;
        std::set<std::u32string> different;
        for (const oi::Detection& d : detections) {
            const std::u32string text = rule_.normalize(d.text);
            const auto length = static_cast<double>(text.size());
            bool good = false;
            if (oi::DateSpan date; rule_.isDate()) {
                if (rule_.findDate(text, &date)) {
                    const double d_days = daysFromToday(date, today);
                    good = inDays(d_days);
                    // 有几个日期时报说明问题的那个：每一条都要对的报第一个不对的，有一条对就行的报第一个对的。
                    if (std::isnan(days) || (inDays(days) == need_all_ && good != need_all_)) {
                        days = d_days;
                    }
                }
            } else {
                good = rule_.matches(text);
            }
            if (good) ++matched;
            // fmin、fmax 忽略 NaN，第一条就把它换掉。
            shortest = std::fmin(shortest, length);
            longest = std::fmax(longest, length);
            lowest = std::fmin(lowest, static_cast<double>(d.confidence));
            different.insert(text);
        }
        const double repeated = count - static_cast<double>(different.size());

        // 没有打开的检查、没有内容可判的检查，结论是未知，不影响总判定；读不到由 count 判。
        // 要“至少一条符合”时，一条都没读到也是不符合。
        const auto check = [](const char* name, double value, const char* unit, double lower,
                              double upper, bool on) {
            Measurement m{name, value, unit, lower, upper, Verdict::kUnknown};
            if (on) m.verdict = value >= lower && value <= upper ? Verdict::kPass : Verdict::kFail;
            return m;
        };
        const bool any_text = !detections.empty();
        return {
            check("count", count, "", static_cast<double>(min_count_),
                  max_count_ < 0 ? kUnlimited : static_cast<double>(max_count_), true),
            check("matched", judge_rule_ ? matched : kNaN, "", need_all_ ? count : 1.0, kUnlimited,
                  judge_rule_ && (any_text || !need_all_)),
            check("days", days, "", earliest_, latest_, !std::isnan(days)),
            check("shortest", shortest, "", static_cast<double>(min_length_), kUnlimited,
                  min_length_ > 0 && any_text),
            check("longest", longest, "", 0.0,
                  max_length_ == 0 ? kUnlimited : static_cast<double>(max_length_),
                  max_length_ > 0 && any_text),
            check("min_confidence", lowest, "", min_confidence_, 1.0,
                  min_confidence_ > 0.0 && any_text),
            check("repeated", repeated, "", 0.0, no_duplicates_ ? 0.0 : kUnlimited,
                  no_duplicates_ && any_text),
        };
    }

    bool ready_ = false;
    oi::TextRule rule_;
    bool judge_rule_ = false;
    bool need_all_ = true;
    double earliest_ = -kUnlimited, latest_ = kUnlimited;  // 日期离今天的天数
    std::int64_t min_count_ = 1, max_count_ = -1, min_length_ = 0, max_length_ = 0;
    double min_confidence_ = 0.0;
    bool no_duplicates_ = false;
};

std::unique_ptr<oi::IOperator> create() { return std::make_unique<JudgeText>(); }

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    *out_status = registry->add(&create);
}
