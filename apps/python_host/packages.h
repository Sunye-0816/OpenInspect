// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 脚本要用的别的包，用户自己给 .whl 来装（任务 045），放在脚本目录的 .packages/ 里。
// 每改一次都装一整套新的到 .packages/<编号>/，装好了才写里面的 packages.json。
// 编号最大、有这个文件的就是现在用的。还在跑的脚本接着用旧的那套，没人用了再删。
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "child_process.h"
#include "oi/status.h"
#include "python_process.h"

namespace oi {
namespace python {

struct Package {
    std::string name;
    std::string version;
    std::string file;  // 装它用的 .whl 叫什么
    std::string sha256;
    std::uint64_t size_bytes = 0;  // .whl 多大
};

// 一个要装的 .whl。
struct PackageFile {
    std::string path;  // 文件在哪，叫什么都行
    std::string name;  // 原来的文件名，系统、版本都写在里面
};

// 为什么装不了、删不了，见 docs/api/service-api.md 3.32。
struct PackageProblem {
    std::string reason;  // bad_package、missing_packages 或 package_in_use
    std::string message;
    std::vector<std::string> names;  // 缺哪些包，或者哪些包要用它
};

// 除了 cancel()，同一时间只能在一个线程里用。
class PackageStore {
public:
    explicit PackageStore(const std::string& scripts_dir);

    // 找现在用的是哪套，不改磁盘上的东西。别的以前先调用。
    void load();

    const std::vector<Package>& list() const { return packages_; }
    // 装好的包在哪，没装过时为空。
    const std::shared_ptr<const std::string>& dir() const { return dir_; }

    // 装上 add 里的（同名的换掉），删掉叫 remove 的（为空时不删）。要么都成，要么什么都不变。
    // 不行时返回 kInvalidArgument（bad_package）或 kFailedPrecondition，原因在 *problem。
    // *changed：要删的本来就没装时为 false。
    Status change(const Runtime& runtime, const std::vector<PackageFile>& add,
                  const std::string& remove, PackageProblem* problem, bool* changed);

    // 删掉没人用了的旧的和装到一半的。只有服务能调用：别的程序不知道服务还在用哪些。
    void sweep();

    // 在别的线程里调用：正在做的 change() 马上停下，以后也不再做。
    void cancel();

private:
    Status ask(const Runtime& runtime, const Json& request, Json* reply);
    Status finish(const Json& packages, const std::string& number);
    void use(const std::string& number, std::vector<Package> packages);

    const std::string scripts_dir_;
    const std::string root_;
    std::uint64_t last_ = 0;  // 用过的最大的编号
    std::string number_;      // 现在用的编号，没装过时为空
    std::vector<Package> packages_;
    std::shared_ptr<const std::string> dir_;
    std::vector<std::weak_ptr<const std::string>> old_;  // 换下来的，还有人拿着就不能删

    std::mutex mutex_;  // 下面两个
    bool cancelled_ = false;
    ChildProcess* child_ = nullptr;
};

}  // namespace python
}  // namespace oi
