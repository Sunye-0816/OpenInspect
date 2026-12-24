// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 显卡加速（docs/api/service-api.md 3.25）的测试：装、删运行库，打开、关掉，运行时用哪个推理后端。
// 用假的显卡、假的插件和一个假的运行库文件，不需要显卡，也不碰 NVIDIA 的东西。退出码 =
// 失败的检查数。
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "acceleration_test_support.h"

namespace {

using namespace station_test;

Json backends(const std::string& detect) {
    return Json::array({{{"node", "detect"}, {"backend", detect}},
                        {{"node", "on_cpu"}, {"backend", "infer.cpu"}}});
}

void testUnavailable() {
    Fixture f;
    f.options.acceleration = {};
    f.start();
    const Json j = f.get();
    CHECK(j["state"] == "unavailable" && j["gpu"].is_null() && j["package"].is_null());
    checkError(f.enable(true), 409, "FailedPrecondition", "acceleration_unavailable", "enable");
    checkError(f.install(f.upload("x")), 409, "FailedPrecondition", "acceleration_unavailable",
               "install");
    CHECK(f.cli->Delete(kUrl + "/runtime", f.admin)->status == 204);
    CHECK(f.backendsOfRun() == backends("infer.cpu"));
}

void testGpus() {
    const auto stateWith = [](std::vector<GpuInfo> gpus) {
        Fixture f;
        g_gpus = std::move(gpus);
        f.start();
        const Json j = f.get();
        return std::make_pair(j["state"].get<std::string>(), j["gpu"]);
    };
    CHECK(stateWith({}) == std::make_pair(std::string("no_gpu"), Json(nullptr)));
    CHECK(stateWith({{"GTX 1080", "591.44", "", 6.1}}).second["problem"] == "not_supported");
    CHECK(stateWith({{"RTX 4060", "560.10", "", 8.9}}).second["problem"] == "driver_too_old");
    CHECK(stateWith({{"GTX 1660", "591.44", "", 7.5}}).first == "not_installed");
    const auto two = stateWith({{"GTX 1080", "591.44", "", 6.1}, kRtx4060});
    CHECK(two.first == "not_installed" && two.second["name"] == kRtx4060.name &&
          two.second["problem"].is_null());
}

void testInstall() {
    Fixture f;
    f.start();
    Json j = f.get();
    CHECK(j["state"] == "not_installed" && j["runtime"].is_null() && j["check_needed"] == true);
    CHECK(j["package"]["file"] == "runtime.whl" && j["package"]["size_bytes"] == kWheel.size() &&
          j["package"]["urls"][1]["source"] == "china" && j["package"]["license"].is_object());
    auto ws = connectEvents(f.server->port());
    CHECK(ws->connect() && ws->send(std::string("{\"type\":\"hello\"}")));
    CHECK(!nextMessageOfType(*ws, "welcome").is_null());

    const std::string id = f.upload(kWheel);
    CHECK(f.cli->Post(kUrl + "/runtime", f.eng, "{}", kJson)->status == 403);
    checkError(f.cli->Post(kUrl + "/runtime", f.admin, "{}", kJson), 400, "InvalidArgument", "",
               "no upload");
    checkError(f.install(id, false), 400, "InvalidArgument", "license_not_accepted", "license");
    checkError(f.install("0000000000000000"), 404, "NotFound", "upload_not_found", "no upload");
    checkError(f.install(f.upload(kWheel + "x")), 400, "InvalidArgument", "bad_runtime", "other");
    checkError(f.enable(true), 409, "FailedPrecondition", "acceleration_unavailable", "enable");

    auto res = f.install(id);
    CHECK(res && res->status == 200);
    j = parseBody(res);
    CHECK(j["state"] == "off" && j["runtime"]["version"] == "1.8.2.18" &&
          j["runtime"]["installed_by"] == "li" && j["check_needed"] == true);
    const Json message = nextMessageOfType(*ws, "acceleration");
    CHECK(message["acceleration"] == j && message["by"] == "li");
    const fs::path runtime = f.data_dir / "acceleration" / "1.8.2.18";
    CHECK(fileText(runtime / "a.dll") == std::string(5000, 'a') &&
          fileText(runtime / "b.dll") == "bbb" && fileText(runtime / "LICENSE.txt") == "NVIDIA" &&
          !fs::exists(runtime / "__init__.py"));
    CHECK(!g_settings.enabled && g_settings.runtime_dir == runtime.u8string());
    // 上传的文件用掉了。
    checkError(f.install(id), 404, "NotFound", "upload_not_found", "used upload");
    checkError(f.enable(true), 409, "FailedPrecondition", "check_needed", "enable");

    // 编译好的模型占的磁盘；删掉时一起删。
    const fs::path compiled = fs::u8path(g_settings.cache_dir) / "a.engine";
    fs::create_directories(compiled.parent_path());
    writeFile(compiled, "12345");
    CHECK(f.get()["cache_bytes"] == 5);
    CHECK(f.cli->Delete(kUrl + "/runtime", f.eng)->status == 403);
    for (int i = 0; i < 2; ++i) CHECK(f.cli->Delete(kUrl + "/runtime", f.admin)->status == 204);
    CHECK(f.get()["state"] == "not_installed" && !fs::exists(runtime) && !fs::exists(compiled));

    CHECK(
        f.audit("acceleration.runtime_install") ==
        std::vector<std::string>({"1.8.2.18 InvalidArgument", "1.8.2.18 NotFound",
                                  "1.8.2.18 InvalidArgument", "1.8.2.18 ok", "1.8.2.18 NotFound"}));
    CHECK(f.audit("acceleration.runtime_remove") == std::vector<std::string>({"1.8.2.18 ok"}));
}

void testRun() {
    Fixture f;
    f.start();
    CHECK(f.install(f.upload(kWheel))->status == 200);
    f.passCheck();
    CHECK(f.get()["state"] == "off" && f.get()["check_needed"] == false);
    CHECK(f.backendsOfRun() == backends("infer.cpu"));
    CHECK(f.cli->Put(kUrl, f.eng, "{\"enabled\": true}", kJson)->status == 403);
    CHECK(f.cli->Put(kUrl, f.admin, "{\"enabled\": 1}", kJson)->status == 400);
    for (int i = 0; i < 2; ++i) CHECK(parseBody(f.enable(true))["state"] == "on");
    CHECK(g_settings.enabled);
    CHECK(f.backendsOfRun() == backends("infer.tensorrt"));

    // 重启以后还是开着的。
    f.start();
    CHECK(f.get()["state"] == "on" && g_settings.enabled);

    // 运行时不能改。
    CHECK(f.cli->Post("/api/v1/run/start", f.eng)->status == 200);
    checkError(f.enable(false), 409, "FailedPrecondition", "running", "disable while running");
    checkError(f.cli->Delete(kUrl + "/runtime", f.admin), 409, "FailedPrecondition", "running",
               "remove while running");
    CHECK(f.cli->Post("/api/v1/run/stop", f.eng)->status == 200);

    // 显卡不见了：下一次运行改用 CPU，好了以后又用显卡。
    auto ws = connectEvents(f.server->port());
    CHECK(ws->connect() && ws->send(std::string("{\"type\":\"hello\"}")));
    CHECK(!nextMessageOfType(*ws, "welcome").is_null());
    g_gpus.clear();
    CHECK(f.backendsOfRun() == backends("infer.cpu") && f.get()["state"] == "no_gpu");
    Json message = nextMessageOfType(*ws, "acceleration");
    CHECK(message["acceleration"]["state"] == "no_gpu" && message["by"].is_null());
    g_gpus = {kRtx4060};
    CHECK(f.backendsOfRun() == backends("infer.tensorrt") && f.get()["state"] == "on");

    // 换了驱动要重新检查，但不会自己关掉。
    g_gpus[0].driver = "600.00";
    CHECK(f.backendsOfRun() == backends("infer.tensorrt") && f.get()["check_needed"] == true);
    CHECK(parseBody(f.enable(false))["state"] == "off" && !g_settings.enabled);
    CHECK(f.backendsOfRun() == backends("infer.cpu"));
    CHECK(f.audit("acceleration.enable") == std::vector<std::string>({kRtx4060.name + " ok"}));
    CHECK(f.audit("acceleration.disable") ==
          std::vector<std::string>({kRtx4060.name + " FailedPrecondition", kRtx4060.name + " ok"}));
}

// 开机时服务比显卡驱动先起来：自动开始运行以前等一会儿，不要一整天都用 CPU。
void testDriverLateAtBoot() {
    Fixture f;
    f.start();
    CHECK(f.install(f.upload(kWheel))->status == 200);
    f.passCheck();
    CHECK(f.enable(true)->status == 200);
    const auto backendsAtBoot = [&f] {
        f.start();
        CHECK(f.server->startRun().ok());
        const Json run = parseBody(f.cli->Get("/api/v1/run"));
        CHECK(f.cli->Post("/api/v1/run/stop", f.eng)->status == 200);
        return run["stations"][0]["backends"];
    };
    const auto ready = std::make_shared<std::atomic<bool>>(false);
    f.options.find_gpus = [ready](const std::string&) {
        return *ready ? g_gpus : std::vector<GpuInfo>{};
    };
    std::thread driver([ready] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        *ready = true;
    });
    CHECK(backendsAtBoot() == backends("infer.tensorrt"));
    driver.join();

    // 显卡真的坏了或者拔了：等不到就用 CPU 开始。手动开始时不等，没打开时也不等。
    *ready = false;
    f.options.gpu_boot_wait = std::chrono::milliseconds(100);
    CHECK(backendsAtBoot() == backends("infer.cpu"));
    f.options.gpu_boot_wait = std::chrono::hours(1);
    f.start();
    CHECK(f.backendsOfRun() == backends("infer.cpu"));
    CHECK(f.enable(false)->status == 200);
    CHECK(backendsAtBoot() == backends("infer.cpu"));
}

void testDamaged() {
    Fixture f;
    f.start();
    CHECK(f.install(f.upload(kWheel))->status == 200);
    f.passCheck();
    CHECK(f.enable(true)->status == 200);
    const fs::path root = f.data_dir / "acceleration";

    // 大小变了马上看得出来，大小没变的启动时核对出来。
    writeFile(root / "1.8.2.18" / "b.dll", "bbbb");
    Json j = f.get();
    CHECK(j["state"] == "broken" && j["error"]["code"] == "Internal");
    CHECK(f.backendsOfRun() == backends("infer.cpu"));
    writeFile(root / "1.8.2.18" / "b.dll", "bbc");
    fs::create_directories(root / ".tmp-1");
    fs::create_directories(root / "1.7");
    f.start();
    CHECK(f.get()["state"] == "broken" && !g_settings.enabled);
    // 没用的目录启动时清掉。
    CHECK(!fs::exists(root / ".tmp-1") && !fs::exists(root / "1.7"));
    // 重新装，换一个目录，装好以后是关着的。
    j = parseBody(f.install(f.upload(kWheel)));
    CHECK(j["state"] == "off" && fileText(root / "1.8.2.18-2" / "b.dll") == "bbb");

    // 软件升级以后要新的运行库。
    const std::string wheel = makeZip({{"a.dll", "1"}, {"b.dll", "2"}, {"LICENSE.txt", "3"}});
    f.options.runtime_package = testPackage(wheel);
    f.options.runtime_package.version = "1.9.0.1";
    f.start();
    CHECK(f.get()["state"] == "outdated" && f.get()["runtime"]["version"] == "1.8.2.18");
    CHECK(parseBody(f.install(f.upload(wheel)))["runtime"]["version"] == "1.9.0.1");
    CHECK(!fs::exists(root / "1.8.2.18-2") && f.get()["state"] == "off");

    // 官方文件里少了要的库：装不上，不留下东西。
    const std::string partial = makeZip({{"a.dll", "1"}});
    f.options.runtime_package = testPackage(partial);
    f.start();
    checkError(f.install(f.upload(partial)), 400, "InvalidArgument", "", "partial");
    CHECK(f.get()["runtime"]["version"] == "1.9.0.1" && !fs::exists(root / "1.8.2.18"));

    // 设置文件坏了：当作没装，运行照旧。
    f.server.reset();
    writeFile(f.data_dir / "acceleration.json", "{");
    f.start();
    CHECK(f.get()["state"] == "not_installed");
    CHECK(f.backendsOfRun() == backends("infer.cpu"));
}

void testDiskFull() {
    TempDir dir;
    oi::station::UploadStoreOptions upload_options;
    upload_options.dir = (dir.path / "uploads").u8string();
    oi::station::UploadStore uploads(upload_options);
    std::unique_ptr<oi::station::UploadStore::Receiver> receiver;
    std::string reason;
    oi::station::Upload upload;
    CHECK(uploads.begin("a", "li", kWheel.size(), &receiver, &reason).ok() &&
          receiver->write(kWheel.data(), kWheel.size()).ok() && receiver->finish(&upload).ok());
    oi::station::AccelerationOptions options;
    options.data_dir = dir.path.u8string();
    options.plugin.configure = [](const oi::tensorrt::Settings&) {};
    options.package = testPackage();
    options.uploads = &uploads;
    options.find_gpus = [](const std::string&) { return std::vector<GpuInfo>(); };
    options.free_bytes = [](const std::string&) { return std::uint64_t{1000}; };
    oi::station::Acceleration full(options);
    full.start();
    CHECK(full.install(upload.id, "li", &reason).code() == StatusCode::kFailedPrecondition &&
          reason == "disk_full");
    // 没有显卡时也能先装。
    options.free_bytes = [](const std::string&) { return std::uint64_t{1} << 40; };
    oi::station::Acceleration good(options);
    good.start();
    CHECK(good.install(upload.id, "li", &reason).ok() && good.state() == "no_gpu" &&
          good.toJson()["runtime"]["version"] == "1.8.2.18");
}

void testPlugin() {
    // 没有这个插件的目录。
    TempDir dir;
    CHECK(!oi::station::findAccelerationPlugin(dir.path.u8string()).configure);
    const oi::station::RuntimePackage p = oi::station::defaultRuntimePackage();
    CHECK(p.version.empty() ||
          (p.sha256.size() == 64 && p.libraries.size() == 2 && p.path.size() > p.file.size()));
}

}  // namespace

int main() {
    RUN_TEST(testUnavailable);
    RUN_TEST(testGpus);
    RUN_TEST(testInstall);
    RUN_TEST(testRun);
    RUN_TEST(testDriverLateAtBoot);
    RUN_TEST(testDamaged);
    RUN_TEST(testDiskFull);
    RUN_TEST(testPlugin);
    if (g_failures.load() == 0) std::cout << "acceleration tests passed\n";
    return g_failures.load();
}
