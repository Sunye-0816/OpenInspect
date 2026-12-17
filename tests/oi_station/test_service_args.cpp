// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Windows 服务命令行拼接、参数转义与服务名校验的跨平台单元测试（三个平台都跑）。

#include <atomic>
#include <iostream>
#include <string>
#include <vector>

#include "windows_service.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                          \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " << #cond << "\n"; \
            ++g_failures;                                                                    \
        }                                                                                    \
    } while (0)

void testServiceNameValidation() {
    CHECK(oi::station::isValidServiceName("OpenInspect"));
    CHECK(oi::station::isValidServiceName("OpenInspect_Test-1"));
    CHECK(!oi::station::isValidServiceName(""));
    CHECK(!oi::station::isValidServiceName("a/b"));
    CHECK(!oi::station::isValidServiceName("a\\b"));
    CHECK(!oi::station::isValidServiceName(std::string("a\nb")));
    CHECK(!oi::station::isValidServiceName(std::string(257, 'x')));
}

void testQuoteWindowsArg() {
    CHECK(oi::station::quoteWindowsArg("--auto-start") == "--auto-start");
    CHECK(oi::station::quoteWindowsArg("") == "\"\"");
    CHECK(oi::station::quoteWindowsArg("C:\\Program Files\\OpenInspect\\oi_station.exe") ==
          "\"C:\\Program Files\\OpenInspect\\oi_station.exe\"");
    // 末尾反斜杠在闭合引号前必须加倍，防止 CommandLineToArgvW 把闭合引号当转义字符。
    CHECK(oi::station::quoteWindowsArg("C:\\Program Files\\OpenInspect\\") ==
          "\"C:\\Program Files\\OpenInspect\\\\\"");
    CHECK(oi::station::quoteWindowsArg("a\\\"b c") == "\"a\\\\\\\"b c\"");
    CHECK(oi::station::quoteWindowsArg("D:\\一号线\\station.json") == "D:\\一号线\\station.json");
    CHECK(oi::station::quoteWindowsArg("D:\\一号线 目录\\station.json") ==
          "\"D:\\一号线 目录\\station.json\"");
}

void testBuildServiceCommandLine() {
    const std::string cmd = oi::station::buildServiceCommandLine(
        "C:\\Program Files\\OpenInspect\\bin\\oi_station.exe", oi::station::kDefaultServiceName,
        {"C:\\ProgramData\\OpenInspect\\station.json", "--plugins",
         "C:\\Program Files\\OpenInspect\\bin\\plugins\\", "--auto-start"});
    CHECK(cmd ==
          "\"C:\\Program Files\\OpenInspect\\bin\\oi_station.exe\" "
          "C:\\ProgramData\\OpenInspect\\station.json --plugins "
          "\"C:\\Program Files\\OpenInspect\\bin\\plugins\\\\\" --auto-start --service");

    const std::string custom = oi::station::buildServiceCommandLine(
        "C:\\bin\\oi_station.exe", "OpenInspectTest", {"C:\\station.json", "--plugins", "C:\\p"});
    CHECK(custom ==
          "C:\\bin\\oi_station.exe C:\\station.json --plugins C:\\p "
          "--service-name OpenInspectTest --service");
}

#if !defined(_WIN32)
void testNonWindowsReturnsUnavailable() {
    std::atomic<bool> stop{false};
    CHECK(oi::station::runWindowsService(
              "OpenInspect", [] { return oi::Status::Ok(); }, [] {}, &stop)
              .code() == oi::StatusCode::kUnavailable);
    CHECK(oi::station::installWindowsService("OpenInspect", {}).code() ==
          oi::StatusCode::kUnavailable);
    CHECK(oi::station::uninstallWindowsService("OpenInspect").code() ==
          oi::StatusCode::kUnavailable);
}
#endif

}  // namespace

int main() {
    testServiceNameValidation();
    testQuoteWindowsArg();
    testBuildServiceCommandLine();
#if !defined(_WIN32)
    testNonWindowsReturnsUnavailable();
#endif
    if (g_failures == 0) {
        std::cout << "all oi_station service args tests passed\n";
    } else {
        std::cerr << g_failures << " check(s) failed\n";
    }
    return g_failures;
}
