// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi/platform.h 的测试。退出码 = 失败的检查数。
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>

#include "oi/platform.h"
#include "oi/plugin_api.h"

namespace fs = std::filesystem;

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

bool contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

bool samePath(const std::string& a, const fs::path& b) {
    std::error_code ec;
    return !a.empty() && fs::equivalent(fs::u8path(a), b, ec) && !ec;
}

const fs::path kTempDir = fs::temp_directory_path() / fs::u8path("oi_平台测试");

void testLoadErrors() {
    void* h = &h;
    CHECK(oi::loadLibrary("x", nullptr).code() == oi::StatusCode::kInvalidArgument);
    CHECK(oi::loadLibrary("", &h).code() == oi::StatusCode::kInvalidArgument);
    CHECK(h == nullptr);

    const std::string missing = (kTempDir / "no_such_library.bin").u8string();
    const oi::Status st = oi::loadLibrary(missing, &h);
    CHECK(st.code() == oi::StatusCode::kNotFound && contains(st.message(), missing));
    CHECK(h == nullptr);

    // 不是动态库的文件。
    const fs::path junk = kTempDir / fs::u8path("不是动态库.bin");
    {
        std::ofstream out(junk, std::ios::binary);
        out << "this is not a shared library\n";
    }
    CHECK(oi::loadLibrary(junk.u8string(), &h).code() == oi::StatusCode::kNotFound);
    CHECK(h == nullptr);

    CHECK(oi::findSymbol(nullptr, "oi_plugin_abi_version") == nullptr);
    CHECK(oi::modulePath(nullptr).empty());
}

void testLoadPlugin() {
#ifdef OI_TEST_PLUGIN_PATH
    const fs::path plugin = fs::u8path(OI_TEST_PLUGIN_PATH);
    void* h = nullptr;
    oi::Status st = oi::loadLibrary(plugin.u8string(), &h);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok() && h != nullptr);
    if (h == nullptr) return;

    void* sym = oi::findSymbol(h, OI_PLUGIN_ABI_SYMBOL);
    CHECK(sym != nullptr);
    if (sym != nullptr) {
        auto abi = reinterpret_cast<OiPluginAbiVersionFn>(sym);
        CHECK(abi() == OI_PLUGIN_ABI_VERSION);
        // 插件用 modulePath 找自己所在的位置。
        CHECK(samePath(oi::modulePath(sym), plugin));
    }
    CHECK(oi::findSymbol(h, "oi_no_such_symbol") == nullptr);
    CHECK(oi::findSymbol(h, nullptr) == nullptr);

    // 同一个文件再加载一次得到同一个句柄，相对路径也一样。
    void* again = nullptr;
    CHECK(oi::loadLibrary(plugin.u8string(), &again).ok() && again == h);
    std::error_code ec;
    const fs::path rel = fs::relative(plugin, fs::current_path(), ec);
    if (!ec && !rel.empty() && rel.is_relative()) {
        void* by_rel = nullptr;
        CHECK(oi::loadLibrary(rel.u8string(), &by_rel).ok() && by_rel == h);
    }

    // 中文路径：复制一份插件再加载，modulePath 给出的也是这个中文路径。
    const fs::path copy = kTempDir / fs::u8path("插件副本" + plugin.extension().u8string());
    fs::copy_file(plugin, copy, fs::copy_options::overwrite_existing, ec);
    CHECK(!ec);
    void* h2 = nullptr;
    st = oi::loadLibrary(copy.u8string(), &h2);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok() && h2 != nullptr && h2 != h);
    void* sym2 = oi::findSymbol(h2, OI_PLUGIN_ABI_SYMBOL);
    CHECK(sym2 != nullptr && sym2 != sym);
    if (sym2 != nullptr) CHECK(samePath(oi::modulePath(sym2), copy));
#endif
}

void testModulePathOfExecutable() {
    static const char kAnchor = 0;
    const std::string self = oi::modulePath(&kAnchor);
    CHECK(fs::u8path(self).is_absolute());
    CHECK(fs::u8path(self).stem().u8string() == "oi_platform_tests");
}

void testEnvironment() {
    const char* name = "OI_PLATFORM_TEST_VARIABLE";
    CHECK(oi::setEnvironmentVariable(name, "value-1").ok());
    const char* got = std::getenv(name);
    CHECK(got != nullptr && std::string(got) == "value-1");
    CHECK(oi::setEnvironmentVariable(name, "value-2").ok());
    got = std::getenv(name);
    CHECK(got != nullptr && std::string(got) == "value-2");

    CHECK(oi::setEnvironmentVariable("", "1").code() == oi::StatusCode::kInvalidArgument);
    CHECK(oi::setEnvironmentVariable("A=B", "1").code() == oi::StatusCode::kInvalidArgument);
    CHECK(oi::setEnvironmentVariable(name, "").code() == oi::StatusCode::kInvalidArgument);
    got = std::getenv(name);
    CHECK(got != nullptr && std::string(got) == "value-2");
}

}  // namespace

int main() {
    std::error_code ec;
    fs::create_directories(kTempDir, ec);
    testLoadErrors();
    testLoadPlugin();
    testModulePathOfExecutable();
    testEnvironment();
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
