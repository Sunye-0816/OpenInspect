// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "packages.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <utility>

#include "python_operator.h"

namespace oi {
namespace python {
namespace {

namespace fs = std::filesystem;

constexpr std::chrono::minutes kChangeTime{10};  // 大的包有几个 GB
constexpr char kListFile[] = "packages.json";

bool isNumber(const std::string& name) {
    return !name.empty() && name.size() < 10 &&
           std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// 格式不对时抛异常。
std::vector<Package> parsePackages(const Json& list) {
    std::vector<Package> packages;
    for (const Json& j : list) {
        Package p;
        p.name = j.at("name").get<std::string>();
        p.version = j.at("version").get<std::string>();
        p.file = j.at("file").get<std::string>();
        p.sha256 = j.at("sha256").get<std::string>();
        p.size_bytes = j.at("size_bytes").get<std::uint64_t>();
        packages.push_back(std::move(p));
    }
    return packages;
}

}  // namespace

PackageStore::PackageStore(const std::string& scripts_dir)
    : scripts_dir_(fs::absolute(fs::u8path(scripts_dir)).u8string()),
      root_((fs::u8path(scripts_dir_) / ".packages").u8string()) {}

void PackageStore::use(const std::string& number, std::vector<Package> packages) {
    if (dir_) old_.push_back(dir_);
    number_ = number;
    packages_ = std::move(packages);
    dir_.reset();
    if (!packages_.empty()) {
        dir_ =
            std::make_shared<const std::string>((fs::u8path(root_) / number_ / "site").u8string());
    }
}

void PackageStore::load() {
    std::vector<std::uint64_t> numbers;
    std::error_code ec;
    for (fs::directory_iterator it(fs::u8path(root_), ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::string name = it->path().filename().u8string();
        if (isNumber(name)) numbers.push_back(std::stoull(name));
    }
    std::sort(numbers.rbegin(), numbers.rend());
    if (numbers.empty()) return;
    last_ = numbers.front();
    for (const std::uint64_t number : numbers) {
        const std::string name = std::to_string(number);
        std::ifstream file(fs::u8path(root_) / name / kListFile, std::ios::binary);
        if (!file) continue;  // 装到一半
        try {
            use(name, parsePackages(Json::parse(file)));
            break;
        } catch (const std::exception&) {
            continue;
        }
    }
}

void PackageStore::sweep() {
    std::vector<std::string> used;
    for (const auto& old : old_) {
        if (const auto dir = old.lock()) {
            used.push_back(fs::u8path(*dir).parent_path().filename().u8string());
        }
    }
    old_.erase(std::remove_if(old_.begin(), old_.end(), [](const auto& o) { return o.expired(); }),
               old_.end());
    std::vector<fs::path> unused;
    std::error_code ec;
    for (fs::directory_iterator it(fs::u8path(root_), ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::string name = it->path().filename().u8string();
        if (isNumber(name) && name != number_ &&
            std::find(used.begin(), used.end(), name) == used.end()) {
            unused.push_back(it->path());
        }
    }
    // 删不掉的（Windows 上还有程序开着里面的文件）下次再删。packages.json
    // 先删，删到一半不会被当成好的。
    for (const fs::path& dir : unused) {
        if (fs::remove(dir / kListFile, ec); !ec) fs::remove_all(dir, ec);
    }
}

void PackageStore::cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_ = true;
    if (child_ != nullptr) child_->kill();
}

Status PackageStore::ask(const Runtime& runtime, const Json& request, Json* reply) {
    const fs::path log_dir = fs::u8path(scripts_dir_) / ".log";
    std::error_code ec;
    fs::create_directories(log_dir, ec);

    std::mutex mutex;
    std::condition_variable changed;
    std::string answer;
    bool ended = false;
    ChildOptions options;
    options.program = runtime.python;
    options.args = {"-I", "-X", "utf8",
                    (fs::u8path(runtime.worker).parent_path() / "packages.py").u8string()};
    options.work_dir = root_;
    options.log_path = (log_dir / "_packages.txt").u8string();
    options.low_priority = true;
    options.on_line = [&](const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex);
        answer = line;
    };
    options.on_end = [&] {
        std::lock_guard<std::mutex> lock(mutex);
        ended = true;
        changed.notify_all();
    };
    trimLog(options.log_path);

    std::unique_ptr<ChildProcess> child;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancelled_) return Status(StatusCode::kUnavailable, "cancelled");
        const Status st = ChildProcess::start(std::move(options), &child);
        if (!st.ok()) return Status(StatusCode::kUnavailable, st.message());
        child_ = child.get();
    }
    child->writeLine(request.dump());  // 写不进去就是它已经退出了，下面会知道
    bool in_time = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        in_time = changed.wait_for(lock, kChangeTime, [&] { return ended; });
    }
    if (!in_time) child->kill();
    const ChildResult result = child->wait();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        child_ = nullptr;
        if (cancelled_) return Status(StatusCode::kUnavailable, "cancelled");
    }
    if (!in_time) {
        return Status(StatusCode::kDeadlineExceeded,
                      "it took longer than " + std::to_string(kChangeTime.count()) + " minutes");
    }
    *reply = Json::parse(answer, nullptr, false);
    if (result.exit_code != 0 || !reply->is_object()) {
        return Status(StatusCode::kInternal, "packages.py failed with code " +
                                                 std::to_string(result.exit_code) + ", see " +
                                                 (log_dir / "_packages.txt").u8string());
    }
    return Status::Ok();
}

Status PackageStore::finish(const Json& packages, const std::string& number) {
    const fs::path path = fs::u8path(root_) / number / kListFile;
    const fs::path part = fs::u8path(path.u8string() + ".part");
    std::vector<Package> parsed;
    try {
        parsed = parsePackages(packages);
    } catch (const std::exception& e) {
        return Status(StatusCode::kInternal, std::string("bad answer from Python: ") + e.what());
    }
    std::ofstream file(part, std::ios::binary);
    file << packages.dump(2) << '\n';
    file.close();
    std::error_code ec;
    if (file) fs::rename(part, path, ec);
    if (!file || ec) return Status(StatusCode::kInternal, "cannot write " + path.u8string());
    use(number, std::move(parsed));
    return Status::Ok();
}

Status PackageStore::change(const Runtime& runtime, const std::vector<PackageFile>& add,
                            const std::string& remove, PackageProblem* problem, bool* changed) {
    *problem = PackageProblem{};
    *changed = false;
    sweep();
    const std::string number = std::to_string(++last_);
    const fs::path into = fs::u8path(root_) / number;
    std::error_code ec;
    fs::create_directories(into, ec);
    if (ec) {
        return Status(StatusCode::kInternal,
                      "cannot create " + into.u8string() + ": " + ec.message());
    }

    Json request = {{"installed", Json::array()},
                    {"add", Json::array()},
                    {"remove", remove.empty() ? Json(nullptr) : Json(remove)},
                    {"into", into.u8string()}};
    for (const Package& p : packages_) {
        request["installed"].push_back(
            (fs::u8path(root_) / number_ / "wheels" / fs::u8path(p.file)).u8string());
    }
    for (const PackageFile& file : add) {
        request["add"].push_back({{"path", file.path}, {"name", file.name}});
    }
    Json reply;
    Status st = ask(runtime, request, &reply);
    if (st.ok()) {
        try {
            if (reply.contains("error")) {
                const Json& error = reply["error"];
                problem->reason = error.at("reason").get<std::string>();
                problem->message = error.at("message").get<std::string>();
                problem->names = error.at("names").get<std::vector<std::string>>();
                st = Status(problem->reason == "bad_package" ? StatusCode::kInvalidArgument
                                                             : StatusCode::kFailedPrecondition,
                            problem->message);
            } else if (!reply.at("packages").is_null()) {
                st = finish(reply["packages"], number);
                *changed = st.ok();
            }
        } catch (const std::exception& e) {
            st = Status(StatusCode::kInternal, std::string("bad answer from Python: ") + e.what());
        }
    }
    if (!*changed) fs::remove_all(into, ec);
    return st;
}

}  // namespace python
}  // namespace oi
