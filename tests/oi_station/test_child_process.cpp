// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 起停子进程（任务 030）的测试，用假的训练程序 fake_child.cpp。退出码 = 失败的检查数。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "child_process.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
using oi::station::ChildOptions;
using oi::station::ChildProcess;
using oi::station::ChildResult;
using oi::station::LineSplitter;

std::atomic<int> g_failures{0};

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            g_failures.fetch_add(1);                                                   \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

const auto kTimeout = std::chrono::seconds(20);

// 收到的行，能等某一行出现。
class Lines {
public:
    void add(const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex_);
        lines_.push_back(line);
        changed_.notify_all();
    }
    bool waitFor(const std::string& line) {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, kTimeout, [&] {
            for (const std::string& l : lines_) {
                if (l == line) return true;
            }
            return false;
        });
    }
    std::vector<std::string> all() {
        std::lock_guard<std::mutex> lock(mutex_);
        return lines_;
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<std::string> lines_;
};

struct Fixture {
    fs::path dir;
    Lines lines;

    Fixture() {
        dir = fs::temp_directory_path() / fs::u8path("oi_子进程 测试");
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);
    }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(dir, ec);
        // Windows 上还有进程占着文件时删不掉。
        CHECK(!ec);
    }

    std::string file(const char* name) const { return (dir / fs::u8path(name)).u8string(); }

    ChildOptions options(std::vector<std::string> args) {
        ChildOptions o;
        o.program = OI_FAKE_CHILD_PATH;
        o.args = std::move(args);
        o.work_dir = dir.u8string();
        o.log_path = file("训练.log");
        o.on_line = [this](const std::string& line) { lines.add(line); };
        return o;
    }

    std::unique_ptr<ChildProcess> start(std::vector<std::string> args) {
        std::unique_ptr<ChildProcess> child;
        const oi::Status st = ChildProcess::start(options(std::move(args)), &child);
        CHECK(st.ok());
        if (!st.ok()) std::cerr << "  " << st.message() << "\n";
        return child;
    }
};

std::string readAll(const std::string& path) {
    std::ifstream in(fs::u8path(path), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// 往文件里写的进程没了：文件不再变长。
bool stopsGrowing(const std::string& path, std::chrono::milliseconds limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    std::error_code ec;
    for (;;) {
        const std::uintmax_t before = fs::file_size(fs::u8path(path), ec);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        if (!ec && fs::file_size(fs::u8path(path), ec) == before) return true;
        if (std::chrono::steady_clock::now() > deadline) return false;
    }
}

void testLineSplitter() {
    std::vector<std::string> got;
    LineSplitter lines(4, [&](const std::string& line) { got.push_back(line); });
    const std::string text = "a\r\n\nabcd\r\nabcde\nabcdefghij\nb\nend";
    for (const char& c : text) lines.add(&c, 1);
    lines.finish();
    const std::vector<std::string> expected = {"a", "", "abcd", "b", "end"};
    CHECK(got == expected);
    got.clear();
    lines.add(text.data(), text.size());
    lines.finish();
    CHECK(got == expected);
}

void testOutput() {
    Fixture f;
    ChildOptions options = f.options({"echo", "空格 和\"引号\"", "a\\", "", "&& echo 不是命令"});
    options.env = {{"OI_CHILD_TEST", "训练"}};
    options.low_priority = true;
    for (int i = 0; i < 2; ++i) {
        std::unique_ptr<ChildProcess> child;
        CHECK(ChildProcess::start(options, &child).ok());
        if (child == nullptr) return;
        const ChildResult result = child->wait();
        CHECK(result.exit_code == 3 && !result.killed);
        // 退出以后：再等还是同样的结果，再结束、再写都没有害处。
        child->kill();
        CHECK(child->wait().exit_code == 3 && !child->wait().killed);
        CHECK(!child->writeLine("stop").ok());
    }
    const std::vector<std::string> once = {
        "空格 和\"引号\"", "a\\", "", "&& echo 不是命令", f.dir.filename().u8string(), "训练"};
    std::vector<std::string> twice = once;
    twice.insert(twice.end(), once.begin(), once.end());
    CHECK(f.lines.all() == twice);
    // 日志接着写，不盖掉前面的。
    const std::string log = readAll(f.file("训练.log"));
    CHECK(log.find("a log line") != log.rfind("a log line"));
}

void testLines() {
    Fixture f;
    ChildOptions options = f.options({"lines"});
    options.max_line_bytes = 1000;
    std::unique_ptr<ChildProcess> child;
    CHECK(ChildProcess::start(options, &child).ok());
    if (child == nullptr) return;
    CHECK(child->wait().exit_code == 0);
    const std::vector<std::string> expected = {"first", "", "windows", "after", "last"};
    CHECK(f.lines.all() == expected);
}

void testStartErrors() {
    Fixture f;
    std::unique_ptr<ChildProcess> child;
    ChildOptions options = f.options({"echo"});
    options.program = f.file("没有这个程序");
    oi::Status st = ChildProcess::start(options, &child);
    CHECK(!st.ok() && child == nullptr);
    CHECK(st.message().find("没有这个程序") != std::string::npos);
    options = f.options({"echo"});
    options.work_dir = f.file("没有这个目录");
    CHECK(!ChildProcess::start(options, &child).ok() && child == nullptr);
    options = f.options({"echo"});
    options.log_path = f.file("没有这个目录/a.log");
    CHECK(!ChildProcess::start(options, &child).ok() && child == nullptr);
    CHECK(f.lines.all().empty());
}

#if !defined(_WIN32)
// 服务打开的文件和端口不能漏给子进程，不然服务重启时端口还占着。Windows 上起的时候就只给三个句柄。
void testInheritedFiles() {
    Fixture f;
    std::ofstream(f.dir / "a") << "x";
    const int fd = ::open((f.dir / "a").c_str(), O_RDONLY);
    CHECK(fd > 2);
    auto child = f.start({"fd", std::to_string(fd)});
    if (child != nullptr) CHECK(child->wait().exit_code == 0);
    ::close(fd);
}
#endif

void testStop() {
    Fixture f;
    auto child = f.start({"stop"});
    if (child == nullptr) return;
    CHECK(f.lines.waitFor("ready"));
    CHECK(child->writeLine("别的").ok());
    CHECK(child->writeLine("stop").ok());
    const ChildResult result = child->wait();
    CHECK(result.exit_code == 0 && !result.killed);
    CHECK(f.lines.all().back() == "stopping");
}

void testKill() {
    Fixture f;
    auto child = f.start({"stop"});
    if (child == nullptr) return;
    CHECK(f.lines.waitFor("ready"));
    // 一个线程在等，另一个线程结束它。
    std::thread killer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        child->kill();
    });
    const auto begin = std::chrono::steady_clock::now();
    const ChildResult result = child->wait();
    CHECK(result.killed && result.exit_code != 0);
    CHECK(std::chrono::steady_clock::now() - begin < kTimeout);
    killer.join();
    // 不等就扔掉：析构时结束。
    child = f.start({"stop"});
    child.reset();
}

void testCrash() {
    Fixture f;
    auto child = f.start({"crash"});
    if (child == nullptr) return;
    const ChildResult result = child->wait();
    CHECK(result.exit_code != 0 && !result.killed);
}

void testProcessTree() {
    Fixture f;
    // 结束时它开的进程也结束。
    const std::string beat = f.file("心跳");
    auto child = f.start({"tree", beat});
    if (child == nullptr) return;
    CHECK(f.lines.waitFor("ready"));
    CHECK(!stopsGrowing(beat, std::chrono::milliseconds(0)));
    child->kill();
    child->wait();
    CHECK(stopsGrowing(beat, std::chrono::milliseconds(0)));

    // 自己退出、留下还占着标准输出的进程：wait() 也会返回，留下的进程结束掉。
    const std::string orphan = f.file("留下的");
    child = f.start({"orphan", orphan});
    if (child == nullptr) return;
    const ChildResult result = child->wait();
    CHECK(result.exit_code == 0 && !result.killed);
    CHECK(stopsGrowing(orphan, std::chrono::milliseconds(0)));
}

void testOwnerDies() {
    Fixture f;
    const std::string beat = f.file("心跳");
    auto owner = f.start({"owner", beat});
    if (owner == nullptr) return;
    CHECK(owner->wait().exit_code == 0);
    CHECK(stopsGrowing(beat, std::chrono::seconds(10)));
}

}  // namespace

int main() {
    testLineSplitter();
    testOutput();
    testLines();
    testStartErrors();
#if !defined(_WIN32)
    testInheritedFiles();
#endif
    testStop();
    testKill();
    testCrash();
    testProcessTree();
    testOwnerDies();
    if (g_failures.load() == 0) std::cout << "all child process tests passed\n";
    return g_failures.load();
}
