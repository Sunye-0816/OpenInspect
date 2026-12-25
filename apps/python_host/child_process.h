// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 起一个子进程，读它的标准输出，管好它的一生：训练程序（任务 030）、Python 算子（任务 045）。
// - 直接起程序，不经过命令行解释器，参数里有什么字符都不会被当成命令。
// - 标准输出一行一行交给调用者；标准错误直接写进日志文件；标准输入用来发命令，也告诉它服务还在。
// - 它再开的进程（训练时的读图进程）和它一起结束：Windows 用作业对象，macOS、Linux 用进程组。
// - 服务崩溃时：Windows 上系统关掉作业对象，里面的进程全部结束；macOS、Linux 上子进程看到
//   标准输入断了自己退出。
// 平台相关的代码都在 child_process.cpp 里。
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "oi/status.h"

namespace oi {

struct ChildOptions {
    std::string program;  // 程序的绝对路径，UTF-8
    std::vector<std::string> args;
    std::string work_dir;  // 必须已经在
    // 加上或者换掉的环境变量，别的照服务的。
    std::vector<std::pair<std::string, std::string>> env;
    std::string log_path;  // 标准错误接着写在这个文件后面
    // 检测还在运行时跑的（检查数据集、下载）让一让。
    bool low_priority = false;
    // Windows 上换成 LocalService 账号跑，见 local_service.h。只有系统账号能用，别的系统上不理。
    bool as_local_service = false;
    // 标准输出的一行，不带换行。在读输出的线程里调用，返回以前不读下一行。
    std::function<void(const std::string& line)> on_line;
    // 一行最长多少字节，更长的整行扔掉。
    std::size_t max_line_bytes = 1024 * 1024;
    // 标准输出断了，也就是它退出了：最后一行交出去以后，在同一个线程里调用一次。
    std::function<void()> on_end;
};

struct ChildResult {
    // 正常退出时是退出码；macOS、Linux 上被信号结束的是 128 + 信号，Windows 上是系统给的代码。
    int exit_code = 0;
    // 是 kill() 结束的。
    bool killed = false;
};

class ChildProcess {
public:
    // 起不来（程序不在、目录不在、日志打不开）时返回错误，说明里有路径和系统给的原因。
    static Status start(ChildOptions options, std::unique_ptr<ChildProcess>* child);

    // 还在跑的话先 kill() 再等它退出。
    virtual ~ChildProcess() = default;

    // 往标准输入写一行。它已经退出或者不读了时返回错误。
    virtual Status writeLine(const std::string& line) = 0;

    // 关掉标准输入，它看到以后自己退出。
    virtual void closeInput() = 0;

    // 马上结束它和它开的所有进程，不等它们退出。可以在任何线程调用，已经退出的话什么也不做。
    virtual void kill() = 0;

    // 等它退出，结束它留下的进程，读完输出。返回以后不再调用 on_line。
    // 只能在一个线程里等，等过了再调用返回同样的结果。
    virtual ChildResult wait() = 0;

protected:
    ChildProcess() = default;
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;
};

// 按 Windows CommandLineToArgvW 逆规则给单个参数加引号和反斜杠转义。
std::string quoteWindowsArg(const std::string& arg);

// 把一段段的输出拆成行：去掉行尾的 \r\n，太长的整行扔掉。
class LineSplitter {
public:
    LineSplitter(std::size_t max_bytes, std::function<void(const std::string&)> on_line)
        : max_bytes_(max_bytes), on_line_(std::move(on_line)) {}

    void add(const char* data, std::size_t size);
    // 读完了：最后一行没有换行也算一行。
    void finish();

private:
    void append(const char* data, std::size_t size);
    void emit();

    std::size_t max_bytes_;
    std::function<void(const std::string&)> on_line_;
    std::string line_;
    bool too_long_ = false;
};

}  // namespace oi
