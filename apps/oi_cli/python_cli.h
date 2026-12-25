// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli 的 Python 算子（任务 045）：run、bench、live 和列出算子都用。
//   --python-dir <目录>  脚本在哪，不写时用流程（工位）文件旁边的 python/
//   --python <解释器>    用哪个 Python，不写时用装好的 python/runtime/ 里的；开发时用
#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "oi/registry.h"

namespace oi {
namespace cli {

struct PythonArgs {
    std::string dir;
    std::string interpreter;
};

// args[*i] 是上面两个选项之一、后面有值时记下来，*i 移到值上，返回 true。
bool parsePythonArg(const std::vector<std::string>& args, std::size_t* i, PythonArgs* out);

// 把脚本登记进 registry。beside 是流程或者工位文件，为空时只看 python.dir。
// 有问题的交给 report，每个一行，不影响别的；没有脚本时什么也不做，也不起 Python。
void loadPythonOperators(const PythonArgs& python, const std::string& beside, Registry* registry,
                         const std::function<void(const std::string&)>& report);

}  // namespace cli
}  // namespace oi
