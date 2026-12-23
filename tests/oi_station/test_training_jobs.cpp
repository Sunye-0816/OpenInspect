// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练任务怎么跑、怎么存（JobRunner，docs/api/service-api.md 3.22）的测试，用假的训练程序
// fake_child.cpp，不用装 Python。退出码 = 失败的检查数。
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "run_test_support.h"
#include "training_jobs.h"

namespace {

using namespace station_test;
using oi::Status;
using oi::StatusCode;
using oi::station::JobRunner;
using oi::station::JobRunnerOptions;
using oi::station::JobStart;

// 推出来的任务对象，能等到某个样子。
class Pushed {
public:
    void add(const Json& job, const Json& epoch_result) {
        std::lock_guard<std::mutex> lock(mutex_);
        jobs_.push_back(job);
        if (!epoch_result.is_null()) epochs_.push_back(epoch_result);
        changed_.notify_all();
    }
    // 等到有一条满足条件，返回它；等不到时返回 null。
    Json waitFor(const std::function<bool(const Json&)>& wanted) {
        std::unique_lock<std::mutex> lock(mutex_);
        Json found;
        const bool ok = changed_.wait_for(lock, std::chrono::seconds(20), [&] {
            const auto it = std::find_if(jobs_.begin(), jobs_.end(), wanted);
            if (it != jobs_.end()) found = *it;
            return it != jobs_.end();
        });
        CHECK(ok);
        return found;
    }
    Json waitForEnd(std::int64_t id) {
        return waitFor([&](const Json& j) { return j["id"] == id && j["state"] != "running"; });
    }
    std::vector<Json> jobs() {
        std::lock_guard<std::mutex> lock(mutex_);
        return jobs_;
    }
    std::vector<Json> epochs() {
        std::lock_guard<std::mutex> lock(mutex_);
        return epochs_;
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<Json> jobs_, epochs_;
};

Json say(const Json& message) {
    Json step;
    step["say"] = message;
    return step;
}

Json progress(const std::string& stage, double fraction) {
    return say({{"type", "progress"}, {"stage", stage}, {"fraction", fraction}});
}

Json epoch(int n) { return say({{"type", "history"}, {"epoch", n}, {"loss", 10.0 / n}}); }

const Json kResult = say({{"type", "result"}, {"result", {{"ok", true}}}});
const Json kWaitStop = {{"wait", "stop"}};

struct Fixture {
    TempDir dir;
    std::string jobs_dir = (dir.path / "jobs").u8string();
    Pushed pushed;
    JobRunner runner;

    explicit Fixture(std::chrono::milliseconds interval = std::chrono::milliseconds(0))
        : runner(options(interval)) {
        runner.open(jobs_dir);
    }
    JobRunnerOptions options(std::chrono::milliseconds interval) {
        JobRunnerOptions o;
        o.progress_interval = interval;
        o.keep_jobs = 3;
        o.on_change = [this](const Json& job, const Json& e) { pushed.add(job, e); };
        return o;
    }
    static JobStart job(const std::vector<Json>& script, const std::string& kind = "train") {
        JobStart start;
        start.program = OI_FAKE_CHILD_PATH;
        start.args = {"-I"};
        start.request = {{"kind", kind}, {"task", "detect"}, {"model", "零件A"}};
        start.worker["script"] = script;
        start.started_by = "zhang";
        return start;
    }
    std::int64_t start(JobStart start) {
        Json j;
        std::string reason;
        CHECK(runner.start(std::move(start), &j, &reason).ok());
        return j.is_object() ? j["id"].get<std::int64_t>() : 0;
    }
    fs::path jobPath(std::int64_t id) const {
        return fs::u8path(jobs_dir) / fs::u8path(std::to_string(id));
    }
};

void testDone() {
    Fixture f;
    CHECK(f.runner.current().is_null());
    JobStart start = Fixture::job({{{"log", "loading\nstep 1\rstep 2\r\n最后一行\n"}},
                                   {{"print", "a library prints this"}},
                                   {{"print", "[1, 2]"}},
                                   progress("prepare", 0.01),
                                   say({{"type", "progress"},
                                        {"stage", "train"},
                                        {"fraction", 1.5},
                                        {"epoch", 1},
                                        {"epochs", 2},
                                        {"other", 1},
                                        {"remaining_sec", "?"}}),
                                   epoch(1),
                                   epoch(2),
                                   {{"write", "model.onnx"}, {"text", "onnx"}},
                                   kResult});
    start.worker["epochs"] = 2;
    std::string published;
    start.publish = [&](const std::string& out_dir, Json* result, std::string*) {
        CHECK((*result)["ok"] == true);
        published = fileText(fs::u8path(out_dir) / "model.onnx");
        *result = {{"model", "零件A"}};
        return Status::Ok();
    };
    Json j;
    std::string reason;
    CHECK(f.runner.start(std::move(start), &j, &reason).ok());
    CHECK(j["id"] == 1 && j["kind"] == "train" && j["state"] == "running" &&
          j["request"]["model"] == "零件A" && j["started_by"] == "zhang" &&
          j["started_at"].is_string() && j["finished_at"].is_null() && j["stage"] == "prepare" &&
          j["progress"] == Json::object() && j["stopping"] == false && j["error"].is_null() &&
          j["result"].is_null());
    const Json done = f.pushed.waitForEnd(1);
    CHECK(done["state"] == "done" && done["result"] == Json({{"model", "零件A"}}) &&
          done["finished_at"].is_string() && done["error"].is_null() && published == "onnx");
    // 不认识的、类型不对的不要，比例夹在 0~1。
    CHECK(done["stage"] == "train" &&
          done["progress"] == Json({{"fraction", 1.0}, {"epoch", 1}, {"epochs", 2}}));
    CHECK(f.pushed.epochs().size() == 2 && f.pushed.epochs()[1]["epoch"] == 2);

    // 任务文件。
    const Json file = Json::parse(fileText(f.jobPath(1) / "worker.json"));
    CHECK(file["format"] == "openinspect.training_job" && file["version"] == 1 &&
          file["kind"] == "train" && file["epochs"] == 2 && file["out"].is_string());
    CHECK(!fs::exists(f.jobPath(1) / "out"));

    Json found, history;
    CHECK(f.runner.current().is_null() && f.runner.find(1, &found, &history));
    CHECK(found == done &&
          history == Json({{{"epoch", 1}, {"loss", 10.0}}, {{"epoch", 2}, {"loss", 5.0}}}));
    CHECK(!f.runner.find(2, &found, &history) && !f.runner.find(-1, &found, &history));
    Json lines;
    bool truncated = true;
    CHECK(f.runner.log(1, 10, &lines, &truncated) && !truncated &&
          lines == Json({"loading", "step 2", "最后一行"}));
    CHECK(f.runner.log(1, 1, &lines, &truncated) && truncated && lines == Json({"最后一行"}));
    CHECK(!f.runner.log(9, 1, &lines, &truncated));
}

void testFailures() {
    Fixture f;
    const auto run = [&](JobStart start) { return f.pushed.waitForEnd(f.start(std::move(start))); };
    Json j = run(Fixture::job({say({{"type", "error"},
                                    {"code", "Unavailable"},
                                    {"reason", "out_of_memory"},
                                    {"message", "no memory"}}),
                               {{"exit", 1}}}));
    CHECK(
        j["state"] == "failed" && j["result"].is_null() &&
        j["error"] ==
            Json({{"code", "Unavailable"}, {"reason", "out_of_memory"}, {"message", "no memory"}}));
    // 没说原因就退出、说做完了但退出码不对、什么都没说就正常退出，都算崩溃。
    for (const auto& script :
         {std::vector<Json>{{{"exit", 3}}}, std::vector<Json>{kResult, {{"exit", 3}}},
          std::vector<Json>{progress("train", 0.5)}}) {
        j = run(Fixture::job(script));
        CHECK(j["state"] == "failed" && j["error"]["reason"] == "crashed");
    }
    JobStart start = Fixture::job({});
    start.program = (f.dir.path / "没有").u8string();
    j = run(std::move(start));
    CHECK(j["state"] == "failed" && j["error"]["reason"] == "environment_broken");
    // 收不走的结果留着。
    start = Fixture::job({{{"write", "model.onnx"}, {"text", "onnx"}}, kResult});
    start.publish = [](const std::string&, Json*, std::string* reason) {
        *reason = "disk_full";
        return Status(StatusCode::kFailedPrecondition, "disk is full");
    };
    j = run(std::move(start));
    CHECK(j["state"] == "failed" && j["result"].is_null() && j["error"]["reason"] == "disk_full" &&
          j["error"]["code"] == "FailedPrecondition");
    CHECK(fs::exists(f.jobPath(j["id"].get<std::int64_t>()) / "out" / "model.onnx"));
}

void testStopAndCancel() {
    Fixture f;
    Json j;
    std::string reason;
    CHECK(f.runner.stop(1, &j, &reason).code() == StatusCode::kNotFound &&
          reason == "job_not_found");
    const auto cannotStop = [&](std::int64_t id) {
        return f.runner.stop(id, &j, &reason).code() == StatusCode::kFailedPrecondition &&
               reason == "cannot_stop";
    };
    // 一轮都没跑完时不能提前结束；跑完一轮以后可以，再按一次也行。
    std::int64_t id = f.start(
        Fixture::job({progress("train", 0.1), {{"wait", "go"}}, epoch(1), kWaitStop, kResult}));
    f.pushed.waitFor([](const Json& job) { return job["stage"] == "train"; });
    CHECK(cannotStop(id));
    CHECK(f.runner.start(Fixture::job({}), &j, &reason).code() == StatusCode::kFailedPrecondition &&
          reason == "job_running");
    bool cancelled = false;
    CHECK(f.runner.cancel(id, &cancelled).ok() && cancelled);
    CHECK(f.runner.find(id, &j, nullptr) && j["state"] == "cancelled" && j["error"].is_null() &&
          !fs::exists(f.jobPath(id) / "out"));
    CHECK(f.runner.cancel(id, &cancelled).ok() && !cancelled);
    CHECK(f.runner.cancel(99, &cancelled).code() == StatusCode::kNotFound);

    id = f.start(Fixture::job({progress("train", 0.1), epoch(1), kWaitStop, kResult}));
    CHECK(waitUntil([&] { return f.runner.stop(id, &j, &reason).ok(); }));
    CHECK(j["stopping"] == true);
    j = f.pushed.waitForEnd(id);
    CHECK(j["state"] == "done" && j["stopping"] == false);
    CHECK(cannotStop(id));  // 已经做完

    // 在导出、不是训练检测分割的，不能提前结束。
    id = f.start(Fixture::job({epoch(1), progress("export", 0.9), kWaitStop}));
    f.pushed.waitFor([&](const Json& job) { return job["id"] == id && job["stage"] == "export"; });
    CHECK(cannotStop(id) && f.runner.cancel(id, &cancelled).ok());
    id = f.start(Fixture::job({epoch(1), progress("train", 0.9), kWaitStop}, "fetch_weights"));
    f.pushed.waitFor([&](const Json& job) { return job["id"] == id && job["stage"] == "train"; });
    CHECK(cannotStop(id) && f.runner.cancel(id, &cancelled).ok());
    // 刚开始就取消。
    id = f.start(Fixture::job({kWaitStop}));
    CHECK(f.runner.cancel(id, &cancelled).ok() && cancelled);
}

void testThrottle() {
    // 间隔很长：开始推一次，中间的都攒着，flush 也不推，结束时推最后的样子。
    Fixture f(std::chrono::hours(1));
    f.start(Fixture::job({progress("train", 0.1), epoch(1), epoch(2), kResult}));
    const Json last = f.pushed.waitForEnd(1);
    f.runner.flush();
    CHECK(f.pushed.jobs().size() == 2 && last["progress"]["fraction"] == 0.1);
    CHECK(f.pushed.epochs().size() == 1 && f.pushed.epochs()[0]["epoch"] == 2);

    // 太密没推的，过了间隔由 flush 推。
    Fixture g(std::chrono::milliseconds(300));
    g.start(Fixture::job({progress("train", 0.1), progress("train", 0.2), kWaitStop}));
    CHECK(waitUntil([&] {
        g.runner.flush();
        const std::vector<Json> jobs = g.pushed.jobs();
        return jobs.back()["progress"].value("fraction", 0.0) == 0.2;
    }));
}

void testRecords() {
    TempDir dir;
    const std::string jobs_dir = (dir.path / "jobs").u8string();
    const auto jobPath = [&](int id) { return dir.path / "jobs" / std::to_string(id); };
    Pushed pushed;
    JobRunnerOptions options;
    options.keep_jobs = 3;
    options.on_change = [&](const Json& job, const Json& e) { pushed.add(job, e); };
    {
        JobRunner runner(options);
        Json j;
        std::string reason;
        bool more = true;
        // 没有训练目录。
        CHECK(!runner.start(Fixture::job({}), &j, &reason).ok() && reason.empty());
        CHECK(runner.list(0, 20, &more).empty() && !more && !runner.find(1, &j, nullptr));
        runner.open(jobs_dir);
        CHECK(runner.list(0, 20, &more).empty() && !more);
        // 留最近 3 个。
        for (int i = 1; i <= 4; ++i) {
            CHECK(runner.start(Fixture::job({kResult}), &j, &reason).ok() && j["id"] == i);
            pushed.waitForEnd(i);
        }
        CHECK(!fs::exists(jobPath(1)) && fs::exists(jobPath(2)));
        std::vector<Json> jobs = runner.list(0, 2, &more);
        CHECK(jobs.size() == 2 && more && jobs[0]["id"] == 4 && jobs[1]["id"] == 3);
        jobs = runner.list(3, 2, &more);
        CHECK(jobs.size() == 1 && !more && jobs[0]["id"] == 2);
        // 服务退出时正在跑的。
        CHECK(runner.start(Fixture::job({epoch(1), kWaitStop}), &j, &reason).ok());
        pushed.waitFor([](const Json& job) { return job["id"] == 5; });
        jobs = runner.list(0, 1, &more);
        CHECK(jobs.size() == 1 && jobs[0]["state"] == "running");
        runner.shutdown();
        CHECK(runner.find(5, &j, nullptr) && j["state"] == "interrupted" &&
              j["finished_at"].is_string());
        CHECK(!runner.start(Fixture::job({}), &j, &reason).ok());
    }
    // 服务崩溃、断电：下次启动时记成 interrupted，历史的最后一行可能只有一半。
    fs::create_directories(jobPath(6) / "out");
    writeFile(jobPath(6) / "job.json",
              R"({"id": 6, "kind": "train", "state": "running", "stopping": true})");
    writeFile(jobPath(6) / "history.jsonl", "{\"epoch\": 1}\n{\"epo");
    writeFile(jobPath(6) / "log.txt", "x\n");
    fs::create_directories(dir.path / "jobs" / "notes");
    fs::create_directories(jobPath(7));  // 刚建好目录就断电
    JobRunner runner(options);
    runner.open(jobs_dir);
    Json j, history;
    CHECK(runner.find(6, &j, &history) && j["state"] == "interrupted" && j["stopping"] == false &&
          j["finished_at"].is_string() && history == Json::array({{{"epoch", 1}}}));
    CHECK(!fs::exists(jobPath(6) / "out"));
    bool more = false;
    CHECK(runner.list(0, 1, &more)[0]["id"] == 6);
    std::string reason;
    CHECK(runner.start(Fixture::job({kResult}), &j, &reason).ok() && j["id"] == 8);
    pushed.waitForEnd(8);
}

}  // namespace

int main() {
    testDone();
    testFailures();
    testStopAndCancel();
    testThrottle();
    testRecords();
    if (g_failures.load() == 0) std::cout << "all training job tests passed\n";
    return g_failures.load();
}
