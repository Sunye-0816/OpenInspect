// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 用户用 Python 写的算子（任务 045）。对流程来说和别的算子一样，脚本在自己的进程里跑：
// - 每个实例一个进程，init() 时起，实例没了就结束。
// - 脚本抛异常：这一件出错，进程接着用。
// - 崩溃、超时：这一件出错，马上重起，下一件最多等它 timeout_ms。
// - 脚本的内容在读声明的时候就定了，重起也用同一份，磁盘上的文件换了不影响。
#pragma once

#include <memory>
#include <string>

#include "oi/operator.h"
#include "python_process.h"

namespace oi {
namespace python {

// 每个 Python 算子都有的参数：一次最多跑多少毫秒。脚本里不用写，也不能写。
constexpr char kTimeoutParam[] = "timeout_ms";

// 一个读过声明的脚本。
struct Script {
    std::string name;    // 文件名，不带 .py
    std::string source;  // 内容
    OperatorInfo info;   // 名字是 python.<name>，带 timeout_ms 参数
    Runtime runtime;
    std::string work_dir;  // 脚本的当前目录，起进程以前建好
    std::string log_path;
};

std::unique_ptr<IOperator> createPythonOperator(std::shared_ptr<const Script> script);

// 日志太长时只留后面一段。正在写它的进程不受影响。
void trimLog(const std::string& log_path);

}  // namespace python
}  // namespace oi
