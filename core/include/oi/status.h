// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>
#include <utility>

namespace oi {

// 错误码。异常不得跨越插件边界，所有可能失败的调用都返回 Status。
enum class StatusCode {
    kOk = 0,
    kInvalidArgument,
    kNotFound,
    kAlreadyExists,
    kFailedPrecondition,
    kPermissionDenied,  // 例如插件的许可证不被允许
    kUnavailable,       // 例如运行时缺少 GPU 或推理后端
    kInternal,
    kDeadlineExceeded,  // 超时，例如在 timeout_ms 内没等到相机的帧
};

class Status {
public:
    Status() = default;
    Status(StatusCode code, std::string message) : code_(code), message_(std::move(message)) {}

    static Status Ok() { return Status(); }

    bool ok() const { return code_ == StatusCode::kOk; }
    StatusCode code() const { return code_; }
    const std::string& message() const { return message_; }

private:
    StatusCode code_ = StatusCode::kOk;
    std::string message_;
};

}  // namespace oi
