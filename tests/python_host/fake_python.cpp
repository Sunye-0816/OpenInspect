// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 顶替 Python 解释器的程序，给 test_python_host.cpp 用：不用装 Python 就能测 C++ 这一头，也能做
// 真的 Python 不会做的坏事。消息的写法见 python/openinspect/worker.py 的开头。
// 脚本的内容是要做什么（下面的 runScript），没有这个词的照常答。
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {

using Json = nlohmann::json;

// 打开共享内存，不关；同一个名字只打开一次，以后名字可能已经删了。
std::uint8_t* openShared(const Json& block) {
    static std::map<std::string, void*> opened;
    const std::string name = block.at("name").get<std::string>();
    if (opened.count(name) != 0) return static_cast<std::uint8_t*>(opened[name]);
    const auto size = block.at("size").get<std::size_t>();
    void* data = nullptr;
#if defined(_WIN32)
    HANDLE mapping = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
    if (mapping != nullptr) data = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, size);
#else
    const int fd = ::shm_open(name.c_str(), O_RDWR, 0);
    if (fd >= 0) {
        data = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (data == MAP_FAILED) data = nullptr;
    }
#endif
    if (data == nullptr) std::_Exit(70);
    opened[name] = data;
    return static_cast<std::uint8_t*>(data);
}

class Fake {
public:
    int serve() {
        say({{"type", "ready"}, {"protocol", 1}});
        std::string line;
        while (std::getline(std::cin, line)) {
            const Json message = Json::parse(line);
            const std::string type = message.at("type").get<std::string>();
            if (type == "init") source_ = message.at("source").get<std::string>();
            Json reply = type == "run" ? run(message) : other(type, message);
            reply["id"] = message.at("id");
            say(reply);
        }
        // 正常收尾，留个记号。
        std::cerr << "goodbye" << std::endl;
        return 0;
    }

private:
    static void say(const Json& message) { std::cout << message.dump() << "\n" << std::flush; }
    static void hang() { std::this_thread::sleep_for(std::chrono::hours(1)); }
    bool does(const char* what) const { return source_.find(what) != std::string::npos; }

    Json other(const std::string& type, const Json& message) {
        if (type == "versions") {
            return {{"versions", {{"python", "3.12.0"}, {"numpy", "2.0"}, {"opencv", nullptr}}}};
        }
        source_ = message.at("source").get<std::string>();
        if (type == "describe") {
            if (does("crash on import")) std::_Exit(9);
            if (does("hang on import")) hang();
            if (does("bad script")) {
                return {{"error", {{"message", "Oops"}, {"line", 3}, {"traceback", "T"}}}};
            }
            if (does("bad info")) return {{"info", {{"label", 5}}}};
            const std::string image = R"({"name": "image", "type": "Image", "label": ""})";
            Json info = Json::parse(R"({"label": "假的", "summary": "", "version": "1.0.0",
                "license": "LicenseRef-User-Script", "side_effects": false, "params": []})");
            info["inputs"] = Json::parse("[" + image + "]");
            info["outputs"] = Json::parse("[" + image + "]");
            if (does("output other")) info["outputs"][0]["name"] = "other";
            if (does("gpl")) info["license"] = "GPL-3.0-only";
            return {{"info", info}};
        }
        if (does("slow start")) std::this_thread::sleep_for(std::chrono::milliseconds(300));
        if (does("init hangs")) hang();
        if (does("init crashes")) std::_Exit(9);
        if (does("print a lot")) std::cerr << std::string(5 * 1024 * 1024, 'x') << "\nend\n";
        return Json::object();
    }

    // 输出 = 输入每个字节加 1，"plus 50" 加 50。
    Json run(const Json& message) {
        ++runs_;
        const Json& spec = message.at("inputs").at(0);
        const auto bytes = spec.at("width").get<std::size_t>() *
                           spec.at("height").get<std::size_t>() *
                           spec.at("channels").get<std::size_t>();
        const std::uint8_t* in = openShared(message.at("in")) + spec.at("offset").get<int>();
        if (does("crash") && in[0] == 13) std::_Exit(3);
        if (does("hang") && in[0] == 13) {
            say({{"id", message.at("id")}, {"type", "slow"}, {"line", 7}});
            hang();
        }
        if (does("noise")) std::cout << "not json\n[1]\n{\"id\": 999}\n{\"type\": 5}\n";
        if (does("no outputs")) return Json::object();
        if (does("huge")) return {{"need", std::uint64_t{1} << 50}};
        if (does("close output")) {
#if defined(_WIN32)
            CloseHandle(GetStdHandle(STD_OUTPUT_HANDLE));
#else
            ::close(1);
#endif
            hang();
        }
        Json out = spec;
        out["offset"] = 0;
        const bool fits = !message.at("out").is_null() &&
                          message.at("out").at("size").get<std::size_t>() >= bytes;
        Json block = message.at("out");
        if (!fits) {
            say({{"id", message.at("id")}, {"need", bytes}});
            std::string line;
            std::getline(std::cin, line);
            const Json answer = Json::parse(line);
            if (answer.at("type") != "output" || answer.at("id") != message.at("id")) {
                std::_Exit(71);
            }
            block = answer.at("out");
        }
        std::uint8_t* memory = openShared(block);
        const int add = does("plus 50") ? 50 : 1;
        for (std::size_t i = 0; i < bytes; ++i) memory[i] = static_cast<std::uint8_t>(in[i] + add);
        if (does("outside")) out["offset"] = block.at("size");
        if (does("wrong type")) out = "image";
        if (does("negative")) out["width"] = -5;
        std::cerr << "in " << message.at("in").at("name").get<std::string>() << std::endl;
        return {{"outputs", Json::array({out})}, {"ms", 0.1}, {"kept", does("keeps")}};
    }

    std::string source_;
    int runs_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
    // python -I -X utf8 -u <worker.py>
    if (argc < 6 || std::strcmp(argv[1], "-I") != 0) return 64;
    if (std::strstr(argv[5], "wrong_protocol") != nullptr) {
        std::cout << R"({"type": "ready", "protocol": 99})" << std::endl;
        std::this_thread::sleep_for(std::chrono::hours(1));
    }
    return Fake().serve();
}
