// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一个目录里的 Python 脚本：找出来，读出每个声明的端口和参数，登记成算子（任务 045）。
// 目录里除了 <名字>.py，还有我们自己建的 .work/<名字>/（脚本的当前目录）和
// .log/<名字>.txt（它的日志）。
#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "oi/registry.h"
#include "oi/status.h"
#include "python_operator.h"
#include "python_process.h"

namespace oi {
namespace python {

// 程序旁边的 python/ 目录（UTF-8），不管在不在。
std::string installedHome();

// Python 装在哪。home 是装好的 python/ 目录（installedHome()），里面有 openinspect/ 和 runtime/。
// python 不为空时用这个解释器，不用 runtime/ 里的，开发时用。没装返回 kUnavailable。
Status findRuntime(const std::string& home, const std::string& python, Runtime* out);

// 脚本的名字：小写字母开头的小写字母、数字、下划线，最多 48 个字符，不是 Python 的关键字。
bool isValidScriptName(const std::string& name);

// 目录里每个 .py 文件的名字（不带 .py），排好序；不合规则的也在里面。目录不在时是空的。
std::vector<std::string> listScripts(const std::string& dir);

struct Versions {
    std::string python;
    std::string numpy;
    std::string opencv;  // 没装时为空
};

// 在单独的进程里读脚本的声明，一个进程读很多个；哪个脚本让它崩了、卡住了，读下一个时换一个进程。
class ScriptReader {
public:
    ScriptReader(Runtime runtime, std::string dir);

    // 脚本不对时返回 kInvalidArgument，原因在 *problem；Python 起不来时返回 kUnavailable。
    Status read(const std::string& name, const std::string& source,
                std::shared_ptr<const Script>* out, ScriptProblem* problem);
    Status versions(Versions* out);

    // 在别的线程里调用：正在读的马上停下，返回 kUnavailable，以后也不再读。
    void cancel();

    const std::string& dir() const { return dir_; }

private:
    Status ask(Json message, Json* reply);
    void close();

    const Runtime runtime_;
    const std::string dir_;
    std::mutex mutex_;  // 换 process_ 的时候、cancel() 里拿着
    bool cancelled_ = false;
    std::unique_ptr<PythonProcess> process_;
};

// 目录里读过的一个脚本。
struct ReadScript {
    std::string name;
    std::string source;                    // 文件的内容
    std::shared_ptr<const Script> script;  // 登记好了的，有错时为空
    ScriptProblem problem;                 // 错在哪
};

// 把 reader 那个目录里的脚本全部登记进 registry（已经有的换掉），一个有错不影响别的。
// 只有 Python 起不来、目录写不了时返回错误。
Status registerScripts(ScriptReader* reader, Registry* registry, std::vector<ReadScript>* scripts);

}  // namespace python
}  // namespace oi
