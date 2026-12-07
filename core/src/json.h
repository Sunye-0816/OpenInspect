// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 核心内部用的只读 JSON 解析器（流程文件等配置用）。不是契约，不对插件公开：
// 核心不依赖第三方库，所以不引入 JSON 库（见 AGENTS.md 第 2 节）。
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "oi/status.h"

namespace oi {
namespace json {

class Value {
public:
    enum class Type { kNull, kBool, kInt, kDouble, kString, kArray, kObject };
    using Array = std::vector<Value>;
    using Member = std::pair<std::string, Value>;
    using Object = std::vector<Member>;  // 保持文件里的顺序

    Type type() const { return type_; }
    bool isNull() const { return type_ == Type::kNull; }
    bool isBool() const { return type_ == Type::kBool; }
    bool isInt() const { return type_ == Type::kInt; }
    // 整数和小数都算数字。
    bool isNumber() const { return type_ == Type::kInt || type_ == Type::kDouble; }
    bool isString() const { return type_ == Type::kString; }
    bool isArray() const { return type_ == Type::kArray; }
    bool isObject() const { return type_ == Type::kObject; }

    // 取值前先用上面的函数判断类型；类型不对时返回零值或空容器。
    bool asBool() const { return bool_; }
    std::int64_t asInt() const { return int_; }
    double asDouble() const { return type_ == Type::kInt ? static_cast<double>(int_) : double_; }
    const std::string& asString() const { return string_; }
    const Array& asArray() const { return array_; }
    const Object& asObject() const { return object_; }

    // 在对象里按键查找；不是对象或没有这个键时返回 nullptr。
    const Value* find(const std::string& key) const;

    // 这个值在文本里开始的位置，从 1 开始计；列按 UTF-8 字符计。
    int line() const { return line_; }
    int column() const { return column_; }
    // "line 3, column 7"，用于错误信息。
    std::string position() const;

    // JSON 里的类型名，例如 "string"、"object"，用于错误信息。
    static const char* typeName(Type type);

private:
    friend class Parser;

    Type type_ = Type::kNull;
    bool bool_ = false;
    std::int64_t int_ = 0;
    double double_ = 0.0;
    std::string string_;
    Array array_;
    Object object_;
    int line_ = 0;
    int column_ = 0;
};

// 解析一段 UTF-8 文本（允许开头的 BOM）。失败时返回 kInvalidArgument，
// 消息形如 "line 3, column 7: expected ':' after object key"。
Status parse(const std::string& text, Value* out);

}  // namespace json
}  // namespace oi
