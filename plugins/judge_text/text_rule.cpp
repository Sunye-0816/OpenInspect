// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "text_rule.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iterator>
#include <utility>

namespace oi {
namespace {

// 不成字的字节变成 U+FFFD，一个字节算一个。
std::u32string decodeUtf8(const std::string& s) {
    std::u32string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const auto first = static_cast<unsigned char>(s[i]);
        const int extra = first < 0x80             ? 0
                          : (first & 0xE0) == 0xC0 ? 1
                          : (first & 0xF0) == 0xE0 ? 2
                          : (first & 0xF8) == 0xF0 ? 3
                                                   : -1;
        char32_t c = extra == 0   ? first
                     : extra == 1 ? first & 0x1Fu
                     : extra == 2 ? first & 0x0Fu
                                  : first & 0x07u;
        bool ok = extra >= 0 && i + static_cast<std::size_t>(extra) < s.size();
        for (int k = 1; ok && k <= extra; ++k) {
            const auto next = static_cast<unsigned char>(s[i + static_cast<std::size_t>(k)]);
            ok = (next & 0xC0) == 0x80;
            c = (c << 6) | (next & 0x3Fu);
        }
        out.push_back(ok ? c : U'\uFFFD');
        i += ok ? static_cast<std::size_t>(extra) + 1 : 1;
    }
    return out;
}

bool isSpace(char32_t c) {
    return c == U' ' || (c >= U'\t' && c <= U'\r') || c == U'\u00A0' || c == U'\u3000' ||
           (c >= U'\u2000' && c <= U'\u200B');
}
bool isDigit(char32_t c) { return c >= U'0' && c <= U'9'; }
bool isLetter(char32_t c) { return (c >= U'A' && c <= U'Z') || (c >= U'a' && c <= U'z'); }
char32_t lower(char32_t c) { return c >= U'A' && c <= U'Z' ? c + (U'a' - U'A') : c; }

// wchar_t 在 Windows 上是 16 位：放不下的字（少用的汉字、表情）拆成两个。
std::wstring toWide(const std::u32string& s) {
    std::wstring out;
    out.reserve(s.size());
    for (const char32_t c : s) {
        if constexpr (sizeof(wchar_t) == 2) {
            if (c > 0xFFFF) {
                out.push_back(static_cast<wchar_t>(0xD800 + ((c - 0x10000) >> 10)));
                out.push_back(static_cast<wchar_t>(0xDC00 + ((c - 0x10000) & 0x3FF)));
                continue;
            }
        }
        out.push_back(static_cast<wchar_t>(c));
    }
    return out;
}

void removeSpaces(std::u32string* text) {
    text->erase(std::remove_if(text->begin(), text->end(), isSpace), text->end());
}

// 公历日期到 1970-01-01 的天数（Howard Hinnant 的 days_from_civil），只用在 1970 年前后几百年。
std::int64_t daysFromCivil(int year, int month, int day) {
    const int y = year - (month <= 2 ? 1 : 0);
    const int era = y / 400;
    const int year_of_era = y - era * 400;
    const int day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const int day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return static_cast<std::int64_t>(era) * 146097 + day_of_era - 719468;
}

}  // namespace

std::int64_t localToday() {
    // localtime 不是线程安全的，各平台的替代函数又不一样，所以反过来用 mktime：从 UTC
    // 的后一天往前， 本机时区的零点已经过了的第一天就是今天。
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    const auto utc_day = static_cast<int>(now / 86400);
    for (int day = utc_day + 1; day >= utc_day - 1; --day) {
        std::tm midnight{};
        midnight.tm_year = 70;
        midnight.tm_mday = 1 + day;
        midnight.tm_isdst = -1;
        const std::time_t start = std::mktime(&midnight);
        if (start != static_cast<std::time_t>(-1) && start <= now) return day;
    }
    return utc_day;
}

Status TextRule::make(const std::string& kind, const std::string& expected, bool ignore_spaces,
                      bool ignore_case, TextRule* out) {
    static const std::pair<const char*, Kind> kKinds[] = {
        {"none", Kind::kNone},          {"equals", Kind::kEquals},
        {"contains", Kind::kContains},  {"starts_with", Kind::kStartsWith},
        {"ends_with", Kind::kEndsWith}, {"format", Kind::kFormat},
        {"regex", Kind::kRegex},        {"date", Kind::kDate}};
    const auto found = std::find_if(std::begin(kKinds), std::end(kKinds),
                                    [&](const auto& item) { return kind == item.first; });
    if (found == std::end(kKinds)) {
        return {StatusCode::kInvalidArgument, "unknown text rule '" + kind + "'"};
    }
    TextRule rule;
    rule.kind_ = found->second;
    rule.ignore_spaces_ = ignore_spaces;
    rule.ignore_case_ = ignore_case;
    if (rule.kind_ == Kind::kNone) {
        *out = std::move(rule);
        return Status::Ok();
    }
    if (rule.kind_ == Kind::kRegex) {
        const std::u32string pattern = decodeUtf8(expected);
        if (pattern.empty()) return {StatusCode::kInvalidArgument, "the expected text is empty"};
        auto flags = std::regex_constants::ECMAScript;
        if (ignore_case) flags |= std::regex_constants::icase;
        try {
            rule.regex_.assign(toWide(pattern), flags);
        } catch (const std::regex_error& e) {
            return {StatusCode::kInvalidArgument,
                    "bad regular expression '" + expected + "': " + e.what()};
        }
        *out = std::move(rule);
        return Status::Ok();
    }
    if (rule.kind_ == Kind::kDate) {
        const Status st = rule.makeDate(expected);
        if (st.ok()) *out = std::move(rule);
        return st;
    }
    rule.expected_ = rule.normalize(expected);
    if (rule.expected_.empty()) {
        return {StatusCode::kInvalidArgument, "the expected text is empty"};
    }
    if (rule.kind_ == Kind::kFormat) {
        const std::u32string& e = rule.expected_;
        for (std::size_t i = 0; i < e.size(); ++i) {
            FormatItem item;
            item.literal = e[i];
            if (e[i] == U'\\') {
                if (++i == e.size()) {
                    return {StatusCode::kInvalidArgument, "the format ends with a backslash"};
                }
                item.literal = e[i];
            } else if (e[i] == U'#') {
                item.what = FormatItem::kDigit;
            } else if (e[i] == U'@') {
                item.what = FormatItem::kLetter;
            } else if (e[i] == U'?') {
                item.what = FormatItem::kAny;
            }
            rule.format_.push_back(item);
        }
    }
    *out = std::move(rule);
    return Status::Ok();
}

Status TextRule::makeDate(const std::string& expected) {
    std::u32string e = decodeUtf8(expected);
    removeSpaces(&e);
    static const std::pair<const char32_t*, FormatItem> kFields[] = {
        {U"YYYY", {FormatItem::kYear4, 0}},
        {U"YY", {FormatItem::kYear2, 0}},
        {U"MM", {FormatItem::kMonth, 0}},
        {U"DD", {FormatItem::kDay, 0}}};
    int years = 0, months = 0, days = 0;
    for (std::size_t i = 0; i < e.size();) {
        const auto field = std::find_if(std::begin(kFields), std::end(kFields), [&](const auto& f) {
            const std::u32string name = f.first;
            return e.compare(i, name.size(), name) == 0;
        });
        if (field != std::end(kFields)) {
            format_.push_back(field->second);
            i += std::u32string(field->first).size();
            const auto what = field->second.what;
            ++(what == FormatItem::kMonth ? months : what == FormatItem::kDay ? days : years);
            continue;
        }
        if (e[i] == U'\\' && ++i == e.size()) {
            return {StatusCode::kInvalidArgument, "the date format ends with a backslash"};
        }
        FormatItem item;
        item.literal = ignore_case_ ? lower(e[i]) : e[i];
        format_.push_back(item);
        ++i;
    }
    if (years != 1 || months != 1 || days > 1) {
        return {StatusCode::kInvalidArgument,
                "the date format '" + expected +
                    "' must have YYYY or YY once, MM once and DD at most once"};
    }
    return Status::Ok();
}

bool TextRule::dateAt(const std::u32string& text, std::size_t pos, DateSpan* out) const {
    int year = 0, month = 0, day = 0;
    for (const FormatItem& item : format_) {
        if (item.what == FormatItem::kLiteral) {
            if (pos >= text.size() || text[pos] != item.literal) return false;
            ++pos;
            continue;
        }
        const std::size_t digits = item.what == FormatItem::kYear4 ? 4 : 2;
        if (text.size() - pos < digits) return false;
        int value = 0;
        for (const std::size_t end = pos + digits; pos < end; ++pos) {
            if (!isDigit(text[pos])) return false;
            value = value * 10 + static_cast<int>(text[pos] - U'0');
        }
        if (item.what == FormatItem::kYear4) {
            // 太离谱的多半是串到了别的数字上，例如批号里的 1120261224。
            if (value < 1900 || value > 2199) return false;
            year = value;
        } else if (item.what == FormatItem::kYear2) {
            year = 2000 + value;
        } else if (item.what == FormatItem::kMonth) {
            if (value < 1 || value > 12) return false;
            month = value;
        } else {
            if (value < 1) return false;
            day = value;
        }
    }
    const std::int64_t first = daysFromCivil(year, month, 1);
    const std::int64_t next =
        month == 12 ? daysFromCivil(year + 1, 1, 1) : daysFromCivil(year, month + 1, 1);
    if (day > next - first) return false;  // 例如 2 月 30 日
    *out = day == 0 ? DateSpan{first, next - 1} : DateSpan{first + day - 1, first + day - 1};
    return true;
}

bool TextRule::findDate(const std::u32string& normalized, DateSpan* out) const {
    if (kind_ != Kind::kDate) return false;
    std::u32string text = normalized;
    removeSpaces(&text);
    for (std::size_t pos = 0; pos < text.size(); ++pos) {
        if (dateAt(text, pos, out)) return true;
    }
    return false;
}

std::u32string TextRule::normalize(const std::string& utf8) const {
    std::u32string text = decodeUtf8(utf8);
    if (ignore_spaces_) removeSpaces(&text);
    if (ignore_case_) std::transform(text.begin(), text.end(), text.begin(), lower);
    return text;
}

bool TextRule::matches(const std::u32string& text) const {
    const std::u32string& e = expected_;
    switch (kind_) {
        case Kind::kNone:
            return true;
        case Kind::kEquals:
            return text == e;
        case Kind::kContains:
            return text.find(e) != std::u32string::npos;
        case Kind::kStartsWith:
            return text.compare(0, e.size(), e) == 0;
        case Kind::kEndsWith:
            return text.size() >= e.size() &&
                   text.compare(text.size() - e.size(), e.size(), e) == 0;
        case Kind::kFormat:
            return text.size() == format_.size() &&
                   std::equal(text.begin(), text.end(), format_.begin(),
                              [](char32_t c, const FormatItem& item) {
                                  switch (item.what) {
                                      case FormatItem::kDigit:
                                          return isDigit(c);
                                      case FormatItem::kLetter:
                                          return isLetter(c);
                                      case FormatItem::kAny:
                                          return true;
                                      default:
                                          break;
                                  }
                                  return c == item.literal;
                              });
        case Kind::kRegex:
            return std::regex_match(toWide(text), regex_);
        case Kind::kDate: {
            DateSpan date;
            return findDate(text, &date);
        }
    }
    return false;
}

}  // namespace oi
