// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 装训练环境（docs/api/service-api.md 3.19）：显卡、代理、训练目录的检查。
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>

#include "config_files.h"
#include "run_test_support.h"
#include "training_setup.h"

namespace {

using namespace station_test;
using oi::StatusCode;
using oi::station::GpuInfo;
using oi::station::TrainingTools;

void testGpuLine() {
    GpuInfo gpu;
    CHECK(oi::station::parseGpuLine("NVIDIA GeForce RTX 4070, 591.44, 8.9\r", &gpu));
    CHECK(gpu.name == "NVIDIA GeForce RTX 4070" && gpu.driver == "591.44" && gpu.problem.empty());
    CHECK(oi::station::parseGpuLine("NVIDIA GeForce GTX 1660, 580.88, 7.5", &gpu) &&
          gpu.problem.empty());
    CHECK(oi::station::parseGpuLine("NVIDIA GeForce GTX 1080, 580.88, 6.1", &gpu) &&
          gpu.problem == "not_supported");
    CHECK(oi::station::parseGpuLine("NVIDIA GeForce RTX 3060, 531.14, 8.6", &gpu) &&
          gpu.problem == "driver_too_old");
    CHECK(oi::station::parseGpuLine("Quadro K600, 425.31", &gpu) &&
          gpu.problem == "driver_too_old");
    for (const char* line : {"", "NVIDIA-SMI has failed because it couldn't communicate", "a,b",
                             "Field \"compute_cap\" is not a valid field to query."}) {
        CHECK(!oi::station::parseGpuLine(line, &gpu));
    }
}

void testProxy() {
    std::string host;
    std::uint16_t port = 0;
    CHECK(oi::station::parseProxy("http://10.0.0.1:7890", &host, &port) && host == "10.0.0.1" &&
          port == 7890);
    CHECK(oi::station::parseProxy("http://proxy.factory.cn:80/", &host, &port) &&
          host == "proxy.factory.cn" && port == 80);
    for (const char* proxy :
         {"", "10.0.0.1:7890", "https://10.0.0.1:7890", "http://10.0.0.1", "http://:80",
          "http://a:b@10.0.0.1:80", "http://10.0.0.1:0", "http://10.0.0.1:65536",
          "http://10.0.0.1:80/x", "http://10.0.0.1:80\r\n", "http://代理:80"}) {
        CHECK(!oi::station::parseProxy(proxy, &host, &port));
    }
}

// 写一份包清单，返回训练工具的目录。
fs::path writeTools(const fs::path& root, const std::string& packages) {
    const fs::path dir = root / fs::u8path("训练工具");
    fs::create_directories(dir / "oi_tools");
    const Json manifest = {{"version", packages},
                           {"python", "3.12.16"},
                           {"packages",
                            {{{"name", "numpy"}, {"size", 10}},
                             {{"name", "torch"}, {"device", "cpu"}, {"size", 100}},
                             {{"name", "torch"}, {"device", "cuda"}, {"size", 1000}}}}};
    writeFile(dir / "oi_tools" / "training_packages.json", manifest.dump());
    return dir;
}

void testTools() {
    TempDir dir;
    TrainingTools tools;
    CHECK(oi::station::loadTrainingTools(dir.path.u8string(), &tools).code() ==
          StatusCode::kNotFound);
    const fs::path tools_dir = writeTools(dir.path, "p1");
    CHECK(oi::station::loadTrainingTools(tools_dir.u8string(), &tools).ok());
    CHECK(tools.dir == tools_dir.u8string() && tools.uv.empty() && tools.packages == "p1" &&
          tools.python == "3.12.16" && tools.cpu_bytes == 440 && tools.cuda_bytes == 4040);
#if defined(_WIN32)
    writeFile(tools_dir / "uv.exe", "uv");
#else
    writeFile(tools_dir / "uv", "uv");
#endif
    CHECK(oi::station::loadTrainingTools(tools_dir.u8string(), &tools).ok() && !tools.uv.empty());
    for (const char* text : {"", "[]", "{}", "{\"version\": 1, \"python\": \"3\"}",
                             "{\"version\": \"1\", \"python\": \"3\", \"packages\": [1]}"}) {
        writeFile(tools_dir / "oi_tools" / "training_packages.json", text);
        CHECK(!oi::station::loadTrainingTools(tools_dir.u8string(), &tools).ok());
    }
}

void testTrainingDir() {
    TempDir dir;
    CHECK(!oi::station::checkTrainingDir("训练").ok());
    writeFile(dir.path / "file", "x");
    CHECK(!oi::station::checkTrainingDir((dir.path / "file").u8string()).ok());
    CHECK(!oi::station::checkTrainingDir(dir.path.u8string()).ok());  // 不是空的
    const fs::path good = dir.path / fs::u8path("训练");
#if defined(_WIN32)
    // 要直接放在盘的根目录下，不能是网络上的。
    CHECK(!oi::station::checkTrainingDir(good.u8string()).ok());
    CHECK(!oi::station::checkTrainingDir("C:\\").ok());
    CHECK(!oi::station::checkTrainingDir("\\\\server\\share\\training").ok());
    CHECK(oi::station::checkTrainingDir("C:\\OpenInspect-不在的目录").ok());
#else
    CHECK(oi::station::checkTrainingDir(good.u8string()).ok());
    fs::create_directories(good);
    CHECK(oi::station::checkTrainingDir(good.u8string()).ok());
#endif
    // 已经有的空目录重新建，自己能往里写。
    CHECK(oi::station::createTrainingDir(good.u8string()).ok() && fs::is_directory(good));
    writeFile(good / "a", "x");
    CHECK(fileText(good / "a") == "x");
    CHECK(!oi::station::createTrainingDir(good.u8string()).ok());
}

}  // namespace

int main() {
    testGpuLine();
    testProxy();
    testTools();
    testTrainingDir();
    if (g_failures.load() == 0) std::cout << "all training setup tests passed\n";
    return g_failures.load();
}
