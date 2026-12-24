// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注助手的进程（AnnotationAssistant，docs/api/service-api.md 3.24）的测试，用假的助手程序
// fake_child.cpp，不用装 Python。退出码 = 失败的检查数。
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "annotation_assistant.h"
#include "run_test_support.h"

namespace {

using namespace station_test;
using namespace std::chrono_literals;
using oi::Status;
using oi::StatusCode;
using oi::station::AnnotationAssistant;
using oi::station::AssistantOptions;
using oi::station::AssistantStart;

// 一个在别的线程里等结果的请求。
struct Asked {
    Status status;
    std::string reason;
    Json result;
    std::thread thread;  // 放在最后：起来的时候上面几个要已经好了

    Asked(AnnotationAssistant& assistant, const std::string& method, const fs::path& image)
        : thread([this, &assistant, method, path = image.u8string()] {
              status = assistant.ask({{"method", method}, {"image", path}}, &result, &reason);
          }) {}
    ~Asked() { wait(); }
    void wait() {
        if (thread.joinable()) thread.join();
    }
    bool is(StatusCode code, const std::string& why) {
        wait();
        return status.code() == code && reason == why;
    }
};

struct Fixture {
    TempDir dir;
    AnnotationAssistant assistant;

    explicit Fixture(AssistantOptions options = {}) : assistant(options) {
        writeFile(dir.path / "weights", "weights");
    }
    AssistantStart start(const std::string& model = "sam2.1-tiny") const {
        AssistantStart s;
        s.model = model;
        s.can_find = model == "sam3";
        s.started_by = "zhang";
        s.program = OI_FAKE_CHILD_PATH;
        s.args = {"-I"};
        s.weights = (dir.path / "weights").u8string();
        s.dir = (dir.path / fs::u8path("训练") / "assistant").u8string();
        return s;
    }
    bool waitFor(const std::string& state) {
        return waitUntil([&] { return assistant.json()["state"] == state; });
    }
    fs::path hold(const std::string& name) {
        const fs::path path = dir.path / name;
        writeFile(path, "x");
        return path;
    }
};

const Json kOff = {{"state", "off"},    {"model", nullptr},      {"can_find", false},
                   {"device", nullptr}, {"started_by", nullptr}, {"error", nullptr}};

void testStartAndStop() {
    Fixture f;
    AnnotationAssistant& a = f.assistant;
    CHECK(a.json() == kOff && a.model().empty());
    f.assistant.stop();
    CHECK(Asked(a, "segment", "a.png").is(StatusCode::kFailedPrecondition, "assistant_off"));

    CHECK(a.start(f.start()).ok() && f.waitFor("ready"));
    CHECK(a.json() == Json({{"state", "ready"},
                            {"model", "sam2.1-tiny"},
                            {"can_find", false},
                            {"device", "cpu"},
                            {"started_by", "zhang"},
                            {"error", nullptr}}));
    Json result;
    std::string reason;
    const Json request = {{"method", "segment"}, {"image", "图 1.png"}, {"region", nullptr}};
    for (int i = 1; i <= 2; ++i) {
        CHECK(a.ask(request, &result, &reason).ok() && reason.empty());
        CHECK(result["request"]["image"] == "图 1.png" && result["request"]["id"] == i &&
              result["elapsed_ms"].is_number_integer());
        // 开着同一个的什么也不做，编号接着往下。
        CHECK(a.start(f.start()).ok());
    }
    CHECK(Asked(a, "find", "a.png").is(StatusCode::kInvalidArgument, "not_supported"));
    CHECK(Asked(a, "segment", "bad.png").is(StatusCode::kInvalidArgument, "bad_image"));

    // 换一个模型。
    CHECK(a.start(f.start("sam3")).ok() && f.waitFor("ready"));
    CHECK(a.model() == "sam3" && a.json()["can_find"] == true);
    CHECK(Asked(a, "find", "a.png").is(StatusCode::kOk, ""));

    a.stop();
    CHECK(a.json() == kOff);
    CHECK(a.start(f.start()).ok() && f.waitFor("ready"));
    a.shutdown();
    CHECK(a.json() == kOff && a.start(f.start()).code() == StatusCode::kUnavailable);
}

void testErrors() {
    Fixture f;
    AnnotationAssistant& a = f.assistant;
    // 程序不在：当场就知道。
    AssistantStart start = f.start();
    start.program = (f.dir.path / "nothing").u8string();
    CHECK(!a.start(start).ok());
    CHECK(a.json()["state"] == "off" && a.json()["error"]["message"].is_string());

    // 权重不对：它自己说原因。
    start = f.start();
    writeFile(f.dir.path / "weights", "");
    CHECK(a.start(start).ok());
    CHECK(waitUntil([&] { return a.json()["error"].is_object(); }));
    CHECK(a.json()["state"] == "off" && a.json()["error"]["message"] == "bad weights");
    writeFile(f.dir.path / "weights", "weights");

    // 中途退出：正在等的都知道了，再开就好。
    CHECK(a.start(f.start()).ok() && a.json()["error"].is_null() && f.waitFor("ready"));
    CHECK(Asked(a, "segment", "crash.png").is(StatusCode::kFailedPrecondition, "assistant_off"));
    CHECK(a.json()["state"] == "off" && a.json()["error"]["reason"] == "crashed");
    CHECK(a.start(f.start()).ok() && f.waitFor("ready"));
    CHECK(Asked(a, "segment", "a.png").is(StatusCode::kOk, ""));
}

void testQueue() {
    AssistantOptions options;
    options.max_waiting = 4;
    Fixture f(options);
    AnnotationAssistant& a = f.assistant;
    CHECK(a.start(f.start()).ok() && f.waitFor("ready"));

    // 正在做的卡住，后面排着：prepare 只留最新的，而且排在 segment 后面。
    const fs::path hold = f.hold("hold");
    Asked running(a, "segment", hold);
    std::this_thread::sleep_for(100ms);
    auto old = std::make_unique<Asked>(a, "prepare", "old.png");
    std::this_thread::sleep_for(100ms);
    Asked fresh(a, "prepare", "new.png");
    CHECK(old->is(StatusCode::kFailedPrecondition, "superseded"));
    Asked click(a, "segment", "click.png");
    Asked second(a, "segment", "second.png");
    std::this_thread::sleep_for(100ms);
    CHECK(Asked(a, "segment", "many.png").is(StatusCode::kUnavailable, "assistant_busy"));
    fs::remove(hold);
    CHECK(running.is(StatusCode::kOk, "") && click.is(StatusCode::kOk, "") &&
          second.is(StatusCode::kOk, "") && fresh.is(StatusCode::kOk, ""));
    CHECK(fresh.result["request"]["id"] == 4 && click.result["request"]["id"] < 4);

    // 关掉时，正在做的和排着的都不等了。
    Asked stuck(a, "segment", f.hold("hold 2"));
    std::this_thread::sleep_for(100ms);
    Asked queued(a, "segment", "a.png");
    std::this_thread::sleep_for(100ms);
    a.stop();
    CHECK(stuck.is(StatusCode::kFailedPrecondition, "assistant_off") &&
          queued.is(StatusCode::kFailedPrecondition, "assistant_off"));
}

void testTimeouts() {
    AssistantOptions options;
    options.timeout = 300ms;
    options.idle = 1500ms;
    Fixture f(options);
    AnnotationAssistant& a = f.assistant;
    CHECK(a.start(f.start()).ok() && f.waitFor("ready"));
    const fs::path hold = f.hold("hold");
    Asked slow(a, "segment", hold);
    std::this_thread::sleep_for(50ms);
    Asked queued(a, "segment", "a.png");
    CHECK(slow.is(StatusCode::kDeadlineExceeded, "") &&
          queued.is(StatusCode::kDeadlineExceeded, ""));
    // 太久的做完了，结果不会给下一个。
    fs::remove(hold);
    CHECK(waitUntil([&] {
        Asked next(a, "segment", "b.png");
        next.wait();
        return next.status.ok() && next.result["request"]["image"] == "b.png";
    }));

    a.flush();
    CHECK(a.json()["state"] == "ready");
    std::this_thread::sleep_for(1600ms);
    a.flush();
    CHECK(a.json() == kOff);
    CHECK(a.start(f.start()).ok() && f.waitFor("ready"));
}

}  // namespace

int main() {
    testStartAndStop();
    testErrors();
    testQueue();
    testTimeouts();
    if (g_failures.load() == 0) std::cout << "all annotation assistant tests passed\n";
    return g_failures.load();
}
