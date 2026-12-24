// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 假的训练程序，给 test_child_process.cpp 和训练任务的测试用。第一个参数是做什么：
//   echo <...>     把参数、工作目录、环境变量 OI_CHILD_TEST 各写一行，标准错误写一行，退出码 3
//   lines          写各种行：带 \r\n 的、太长的、最后一行没有换行的
//   stop           收到 “stop” 就正常退出；标准输入断了退出码 7
//   crash          abort()
//   fd <编号>      （macOS、Linux）这个文件描述符开着时退出码 1，没开时 0
//   beat <文件>    每 20 毫秒往文件后面写一个字节，标准输入断了就退出
//   tree <文件>    再开一个不理会标准输入、一直写文件的进程，自己等着
//   orphan <文件>  同上，但自己马上退出
//   owner <文件>   用 ChildProcess 起一个 beat，然后不收拾就没了，当成服务崩溃
//   -I ... <任务文件>  和真的训练程序一样的参数，见 runScript；任务文件是标注助手的，见
//   runAnnotator
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>

#include "api_json.h"
#include "child_process.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;

[[noreturn]] void beatForever(const std::string& file) {
    for (;;) {
        std::ofstream(fs::u8path(file), std::ios::binary | std::ios::app) << '.';
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void waitForFile(const std::string& file) {
    std::error_code ec;
    while (!fs::exists(fs::u8path(file), ec)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// 像读图进程那样再开一个自己：和自己在同一个进程组（作业）里，标准输出也接着用。
void startBeatForever(const std::string& self, const std::string& file) {
#if defined(_WIN32)
    std::wstring command = fs::u8path("\"" + self + "\" beat-forever \"" + file + "\"").wstring();
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                        &startup, &info)) {
        std::exit(9);
    }
    CloseHandle(info.hThread);
    CloseHandle(info.hProcess);
#else
    static_cast<void>(self);
    if (fork() == 0) beatForever(file);
#endif
    waitForFile(file);
}

// 假的标注助手找出的目标：点过的点（不要的不算）往外 20 像素、拖的框，合起来的方块。点在左上角 10
// 像素里的当成没找到。
oi::station::Json fakeOutline(const oi::station::Json& request) {
    using oi::station::Json;
    double left = 1e9;
    double top = 1e9;
    double right = -1e9;
    double bottom = -1e9;
    const auto add = [&](double x0, double y0, double x1, double y1) {
        left = std::min(left, x0);
        top = std::min(top, y0);
        right = std::max(right, x1);
        bottom = std::max(bottom, y1);
    };
    for (const Json& p : request["points"]) {
        const double x = p[0].get<double>();
        const double y = p[1].get<double>();
        if (x < 10 && y < 10) return nullptr;
        if (p[2] == 1) add(x - 20, y - 20, x + 20, y + 20);
    }
    const Json& b = request["box"];
    if (!b.is_null()) {
        const double x = b[0].get<double>();
        const double y = b[1].get<double>();
        add(x, y, x + b[2].get<double>(), y + b[3].get<double>());
    }
    return {{"box", {left, top, right - left, bottom - top}},
            {"polygons", Json::array({{left, top, right, top, right, bottom, left, bottom}})},
            {"score", 0.97}};
}

// 假的标注助手找出的相同的：框住的那个，和它右边一个比一个不像的三个。
oi::station::Json fakeAlike(const oi::station::Json& request) {
    using oi::station::Json;
    Json objects = Json::array();
    for (const Json& box : request["boxes"]) {
        for (int i = 0; i < 4; ++i) {
            Json moved = {{"points", Json::array()}, {"box", box}};
            moved["box"][0] = box[0].get<double>() + 2 * i * box[2].get<double>();
            Json object = fakeOutline(moved);
            object["score"] = 0.95 - 0.2 * i;
            objects.push_back(std::move(object));
        }
    }
    return objects;
}

// 假的标注助手（python/oi_tools/annotator.py）。权重文件是空的就起不来。图片的路径里有这些字时：hold
// 等 这个文件没了才回答，bad 打不开，crash 中途退出，别的把请求原样放在结果里，另带上找出的目标。
int runAnnotator(const oi::station::Json& job) {
    using oi::station::Json;
    const auto say = [](const Json& message) { std::cout << message.dump() << std::endl; };
    std::error_code ec;
    if (fs::file_size(fs::u8path(job["weights"].get<std::string>()), ec) == 0 || ec) {
        say({{"type", "error"}, {"code", "Internal"}, {"message", "bad weights"}});
        return 1;
    }
    std::cout << "一行别的" << std::endl;
    say({{"type", "ready"}, {"device", "cpu"}, {"can_find", job["model"] == "sam3"}});
    for (std::string line; std::getline(std::cin, line);) {
        const Json request = Json::parse(line);
        const std::string image = request["image"].get<std::string>();
        const auto has = [&](const char* word) { return image.find(word) != std::string::npos; };
        Json reply = {{"type", "reply"}, {"id", request["id"]}};
        while (has("hold") && fs::exists(fs::u8path(image), ec)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (has("crash")) return 5;
        if (has("bad")) {
            reply["error"] = {{"code", "Internal"}, {"reason", "bad_image"}, {"message", "bad"}};
        } else {
            reply["result"] = {{"request", request}};
            if (request.contains("points")) reply["result"]["object"] = fakeOutline(request);
            if (request.contains("boxes")) reply["result"]["objects"] = fakeAlike(request);
        }
        say(reply);
    }
    return 9;
}

// 照任务文件里 script（测试加进去的）一步一步做：say 往标准输出写一条 JSON，print 写一行别的，log
// 写标准错误，write、text 往 out 里写文件，wait 等标准输入的一行（断了退出码 9），exit 退出。
int runScript(const std::string& job_file) {
    std::ifstream file(fs::u8path(job_file), std::ios::binary);
    oi::station::Json job = oi::station::Json::parse(file);
    if (job["format"] == "openinspect.annotator") return runAnnotator(job);
    const fs::path out = fs::u8path(job["out"].get<std::string>());
    if (!job.contains("script")) {
        // 从接口开始的任务：测试把 script 放在 jobs/script.json。
        std::ifstream script(out.parent_path().parent_path() / "script.json", std::ios::binary);
        job["script"] = oi::station::Json::parse(script);
    }
    for (const auto& step : job["script"]) {
        if (step.contains("say")) std::cout << step["say"].dump() << std::endl;
        if (step.contains("print")) std::cout << step["print"].get<std::string>() << std::endl;
        if (step.contains("log")) std::cerr << step["log"].get<std::string>() << std::flush;
        if (step.contains("write")) {
            const fs::path path = out / fs::u8path(step["write"].get<std::string>());
            fs::create_directories(path.parent_path());
            std::ofstream(path) << step["text"].get<std::string>();
        }
        if (step.contains("wait")) {
            for (std::string line; line != step["wait"];) {
                if (!std::getline(std::cin, line)) return 9;
            }
        }
        if (step.contains("exit")) return step["exit"].get<int>();
    }
    return 0;
}

int run(const std::string& self, const std::string& mode, int argc, char** argv) {
    const std::string file = argc > 2 ? argv[2] : "";
    if (mode == "echo") {
        for (int i = 2; i < argc; ++i) std::cout << argv[i] << "\n";
        std::cout << fs::current_path().filename().u8string() << "\n";
        const char* value = std::getenv("OI_CHILD_TEST");
        std::cout << (value == nullptr ? "(none)" : value) << "\n";
        std::cerr << "a log line" << std::endl;
        return 3;
    }
    if (mode == "lines") {
#if defined(_WIN32)
        _setmode(_fileno(stdout), _O_BINARY);  // 换行照原样写
#endif
        std::cout << "first\n\nwindows\r\n" << std::string(5000, 'x') << "\nafter\nlast";
        return 0;
    }
    if (mode == "stop") {
        std::cout << "ready" << std::endl;
        std::string line;
        while (std::getline(std::cin, line)) {
            if (line == "stop") {
                std::cout << "stopping" << std::endl;
                return 0;
            }
        }
        return 7;
    }
    if (mode == "crash") std::abort();
    // 训练程序（python -I …），或者带它起来的 uv（uv run … python -I …）
    if (mode == "-I" || mode == "run") return runScript(argv[argc - 1]);
#if !defined(_WIN32)
    if (mode == "fd") return ::lseek(std::atoi(argv[2]), 0, SEEK_CUR) >= 0 ? 1 : 0;
#endif
    if (mode == "beat") {
        std::thread(beatForever, file).detach();
        while (std::cin.get() != std::char_traits<char>::eof()) {
        }
        std::_Exit(0);
    }
    if (mode == "beat-forever") beatForever(file);
    if (mode == "tree" || mode == "orphan") {
        startBeatForever(self, file);
        std::cout << "ready" << std::endl;
        if (mode == "orphan") return 0;
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (mode == "owner") {
        oi::station::ChildOptions options;
        options.program = self;
        options.args = {"beat", file};
        options.work_dir = fs::current_path().u8string();
        options.log_path = file + ".log";
        std::unique_ptr<oi::station::ChildProcess> child;
        if (!oi::station::ChildProcess::start(options, &child).ok()) return 8;
        waitForFile(file);
        std::_Exit(0);  // 不调用析构函数
    }
    return 2;
}

}  // namespace

int main(int argc, char** argv) { return argc < 2 ? 2 : run(argv[0], argv[1], argc, argv); }
