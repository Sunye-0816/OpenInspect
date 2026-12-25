// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 用户写的 Python 算子（docs/api/service-api.md 3.32）：工位文件旁边 python/ 目录里的脚本、
// 它们在注册表里的登记、另外装的包。脚本怎么跑见 apps/python_host/。
// 列表每次都现看磁盘，登记只在服务启动、存脚本、装包时做，在外面改过的文件会标成“还没用上”。
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "config_files.h"
#include "oi/operator.h"
#include "oi/registry.h"
#include "oi/status.h"
#include "packages.h"
#include "python_library.h"

namespace oi {
namespace station {

// 脚本最大 1 MiB。
constexpr std::size_t kMaxPythonScriptBytes = 1024 * 1024;

// 一个脚本文件现在的样子。
struct PythonScriptInfo {
    std::string name;      // 文件名，不带 .py
    std::string label;     // 没登记上时为空
    std::string revision;  // 文件的，读不了时为空
    // "bad_script"：有错，没登记上；"not_loaded"：在外面拷进来、改过的，还没用上。平时为空。
    std::string problem_code;
    python::ScriptProblem problem;
    std::uint64_t size_bytes = 0;
    std::chrono::system_clock::time_point time;
};

class PythonScripts {
public:
    enum class State {
        kReady,
        kUnavailable,  // 没装
        kBroken,       // 装了，起不来
    };

    struct Options {
        std::string dir;          // 脚本的目录（UTF-8），不用先建好
        std::string home;         // 装好的 python/ 目录，空表示没装
        std::string interpreter;  // 用这个解释器，不用 home 里的；开发时用
    };

    // registry 要比它活得久。它只动名字以 "python." 开头的算子。
    PythonScripts(Registry* registry, Options options);

    // 起 Python，把目录里的脚本全部登记，可能要很久。服务启动时调用一次，做完以前不能让别人用
    // 注册表里的算子。
    void load();
    // 等 load() 做完。load() 以前调用会一直等。
    void waitLoaded();
    // 服务要退出：正在做的 load()、check()、changePackages() 马上停下。
    void cancel();

    // 下面的都在 load() 做完以后调用。
    State state() const;
    Status error() const;  // kBroken 时是原因，平时 Ok
    python::Versions versions() const;
    std::vector<python::Package> packages() const;
    const std::string& dir() const { return options_.dir; }

    // 按名字排。
    std::vector<PythonScriptInfo> list() const;
    // file 不为空时给出文件的内容。
    bool find(const std::string& name, PythonScriptInfo* out, ConfigText* file = nullptr) const;
    std::string pathOf(const std::string& name) const;
    std::string logPathOf(const std::string& name) const;

    // 算子 op 现在登记着的脚本的版本号，不是 Python 算子、没登记时为空。
    std::string loadedRevision(const std::string& op) const;

    // 下面几个同一时间只能有一个。
    // 检查一个脚本能不能用，还不登记，最多等 60 秒。脚本不对时返回
    // kInvalidArgument，原因在 *problem；state() 不是 kReady、Python 起不来时返回 kUnavailable。
    Status check(const std::string& name, const std::string& source,
                 std::shared_ptr<const python::Script>* script, python::ScriptProblem* problem);
    // 写文件，换上检查过的脚本。*interface_changed 是和原来登记着的比，端口、参数变了没有；原来有
    // 文件（replacing）却没登记上，没法比时也算变了。
    Status save(const std::shared_ptr<const python::Script>& script, bool replacing,
                bool* interface_changed);
    // 删掉文件和登记。
    Status remove(const std::string& name);
    // 装、删另外的包，参数和返回的见 PackageStore::change()。*changed 时已经把脚本重新读了一遍
    // （原来缺包的能用了，或者反过来），接着要调用 registerRead()，才登记、换上新的包。
    Status changePackages(const std::vector<python::PackageFile>& add, const std::string& remove,
                          python::PackageProblem* problem, bool* changed);
    // 换上刚读好的，马上就完。
    void registerRead();
    // 换下来的包没人用了就删掉。注册表以外还拿着旧脚本的（试跑的流程）放开以后调用。
    void sweepPackages() { store_.sweep(); }

private:
    struct Loaded {
        std::string revision;
        std::shared_ptr<const python::Script> script;  // 有错时为空
        python::ScriptProblem problem;
    };

    // 起 Python，把目录里的脚本全部读一遍，放进 read_，还不动注册表。
    void readAll();
    Status notReady() const;  // 为什么现在不能用，kUnavailable
    PythonScriptInfo describe(const std::string& name, const Status& st,
                              const ConfigText& file) const;
    // 让 cancel() 管得着正在用的 reader。
    class Using;

    Registry* const registry_;
    const Options options_;
    python::PackageStore store_;
    python::Runtime runtime_;  // load()、changePackages() 里定
    // 读好了还没登记的。
    struct Read {
        Status status;  // Python 起不来时是原因
        python::Versions versions;
        std::vector<python::ReadScript> scripts;
    } read_;

    mutable std::mutex mutex_;  // 下面的
    std::condition_variable loaded_changed_;
    bool loaded_ = false;
    bool cancelled_ = false;
    python::ScriptReader* reader_ = nullptr;
    State state_ = State::kUnavailable;
    Status error_;
    python::Versions versions_;
    std::vector<python::Package> packages_;
    std::map<std::string, Loaded> scripts_;
};

}  // namespace station
}  // namespace oi
