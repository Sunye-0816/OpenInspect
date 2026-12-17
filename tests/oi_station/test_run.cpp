// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务的运行（docs/api/service-api.md 3.6、3.8），用假相机驱动 acquire.fake_run 和示例插件的
// 亮点计数流程（tests/data/cli/count_bright.json）：
// 1. RunManager：开始以后统计在涨；工位的状态跟着相机事件（相机打不开的工位等它上线）；重复开始；
//    停止以后统计和留着的帧还在，下次开始清掉；开始失败记进 last_error，上次运行的统计和帧不变；
//    工位文件、流程、设参数出错；不能存图的版本遇到要存图的工位；只留最近几帧；存图的计数；
// 2. HTTP：运行的三个资源（角色、409、审计日志 run.start 和 run.stop），帧的列表、整张缩小图和
//    原图局部（第 5 节的头和像素、station_not_found、frame_gone、out_of_image、参数检查），
//    自动开始，服务退出时停止运行。
// 退出码 = 失败的检查数。
#include <httplib.h>
#include <sqlite3.h>

#include <atomic>
#include <cstdint>
#include <future>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "api_json.h"
#include "image_file.h"
#include "output_json.h"
#include "run_manager.h"
#include "run_test_support.h"
#include "station_server.h"

namespace {

using namespace station_test;
using oi::station::RunState;

// ---------------------------------------------------------------------------
// 1. RunManager
// ---------------------------------------------------------------------------

void testStartAndStop() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path, {station("top", "cam_a"), station("side", "missing")});
    oi::station::RunManagerOptions options;
    options.station_file = station_path.u8string();
    options.keep_frames = 3;
    options.data_dir = dir.path.u8string();
    oi::station::RunManager run(testRegistry(), options);

    // 还没运行过：按磁盘上的工位文件列出，统计全为 0。
    Json j = run.toJson();
    CHECK(j["state"] == "stopped" && j["started_at"].is_null() && j["started_by"].is_null() &&
          j["last_error"].is_null());
    CHECK(j["stations"].size() == 2 && j["stations"][0]["id"] == "top" &&
          j["stations"][0]["state"] == "stopped" && j["stations"][0]["camera_message"] == "" &&
          cyclesOf(j, 0) == 0 && j["stations"][0]["total"]["flow_ms"]["p95"] == 0.0);
    std::vector<oi::station::KeptFrame> frames;
    CHECK(!run.listFrames("top", &frames));

    bool conflict = true;
    oi::Status st = run.start("zhang", &conflict);
    CHECK(st.ok() && !conflict);
    if (!st.ok()) std::cerr << "  start: " << st.message() << "\n";
    CHECK(run.state() == RunState::kRunning);
    j = run.toJson();
    CHECK(j["state"] == "running" && j["started_by"] == "zhang" && j["started_at"].is_string());
    CHECK(j["stations"][0]["state"] == "running");
    // 相机打不开不算失败：这个工位等它上线。
    CHECK(j["stations"][1]["id"] == "side" && j["stations"][1]["state"] == "waiting_camera" &&
          j["stations"][1]["camera_message"] == "camera missing is not connected");
    CHECK(waitUntil([&] { return cyclesOf(run.toJson(), 0) >= 5; }));

    // 不是 stopped 时不能开始。
    st = run.start("li", &conflict);
    CHECK(st.code() == oi::StatusCode::kFailedPrecondition && conflict);

    // 只留最近 3 帧，从新到旧，序号连续；帧号是相机给的。
    CHECK(run.listFrames("top", &frames) && frames.size() == 3);
    if (frames.size() == 3) {
        CHECK(frames[0].seq == frames[1].seq + 1 && frames[1].seq == frames[2].seq + 1);
        CHECK(frames[0].frame_id == frames[0].seq + kFirstFrameId - 1);
        CHECK(frames[0].image.width == kFrameWidth && frames[0].image.height == kFrameHeight);
        oi::station::KeptFrame frame;
        CHECK(run.findFrame("top", frames[1].seq, &frame) == oi::station::FrameLookup::kFound);
        CHECK(frame.seq == frames[1].seq && frame.image.data == frames[1].image.data);
        CHECK(run.findFrame("top", 1, &frame) == oi::station::FrameLookup::kGone);
        CHECK(run.findFrame("nope", 1, &frame) == oi::station::FrameLookup::kNoStation);
    }
    CHECK(run.listFrames("side", &frames) && frames.empty());

    bool stopped_here = false;
    CHECK(run.stop("zhang", &stopped_here).ok() && stopped_here);
    CHECK(run.state() == RunState::kStopped);
    CHECK(run.stop("zhang", &stopped_here).ok() && !stopped_here);

    // 停止以后保留统计和留着的帧。
    j = run.toJson();
    const std::uint64_t cycles = cyclesOf(j, 0);
    CHECK(j["state"] == "stopped" && j["stations"][0]["state"] == "stopped" &&
          j["stations"][1]["state"] == "stopped" && cycles >= 5);
    CHECK(j["stations"][0]["total"]["recorded"] == cycles &&
          j["stations"][0]["total"]["record_dropped"] == 0 &&
          j["stations"][1]["total"]["recorded"] == 0);
    CHECK(j["stations"][0]["total"]["pass_count"] == cycles &&
          j["stations"][0]["total"]["timing_count"] == cycles &&
          j["stations"][0]["total"]["flow_ms"]["max"].get<double>() > 0.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(cyclesOf(run.toJson(), 0) == cycles);
    CHECK(run.listFrames("top", &frames) && frames.size() == 3);

    // 开始失败：记进 last_error，上次运行的统计和帧不变。
    writeFile(station_path, "{not json");
    st = run.start("li", &conflict);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument && !conflict);
    j = run.toJson();
    CHECK(j["state"] == "stopped" && j["last_error"]["code"] == "InvalidArgument" &&
          j["last_error"]["message"].is_string() && j["last_error"]["time"].is_string());
    CHECK(j["started_by"] == "zhang" && cyclesOf(j, 0) == cycles);
    CHECK(run.listFrames("top", &frames) && frames.size() == 3);

    // 下次开始成功：清掉 last_error、上次的统计和帧，按新的工位文件运行。
    g_bright_pixels = 20;
    writeStationFile(station_path, {station("top", "cam_a")});
    st = run.start("", &conflict);
    CHECK(st.ok());
    j = run.toJson();
    CHECK(j["last_error"].is_null() && j["started_by"].is_null() && j["stations"].size() == 1);
    CHECK(!run.listFrames("side", &frames));
    CHECK(waitUntil([&] { return cyclesOf(run.toJson(), 0) >= 3; }));
    CHECK(run.stop("zhang", &stopped_here).ok() && stopped_here);
    j = run.toJson();
    CHECK(j["stations"][0]["total"]["fail_count"] == cyclesOf(j, 0));
    g_bright_pixels = 0;
}

void testStartErrors() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    oi::station::RunManagerOptions options;
    options.station_file = station_path.u8string();
    oi::station::RunManager run(testRegistry(), options);
    bool conflict = false;

    // 工位文件不在。
    oi::Status st = run.start("zhang", &conflict);
    CHECK(st.code() == oi::StatusCode::kNotFound && run.state() == RunState::kStopped);
    CHECK(run.toJson()["last_error"]["code"] == "NotFound");
    CHECK(run.toJson()["stations"].empty());

    // 流程文件不在：错误信息带工位 ID。
    Json bad_flow = station("top", "cam_a");
    bad_flow["flow"] = (dir.path / "no_such_flow.json").u8string();
    writeStationFile(station_path, {bad_flow});
    st = run.start("zhang", &conflict);
    CHECK(!st.ok() && st.message().find("'top'") != std::string::npos);

    // 设参数出错。
    Json bad_feature = station("top", "cam_a");
    bad_feature["cameras"][0]["features"] = Json::array({{{"name", "Broken"}, {"value", "1"}}});
    writeStationFile(station_path, {bad_feature});
    st = run.start("zhang", &conflict);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument &&
          st.message().find("'top'") != std::string::npos);

    // 这个版本不能存图（没给写文件的函数）。
    Json saving = station("top", "cam_a");
    saving["save_images"] = {{"when", "ng"}, {"dir", (dir.path / "images").u8string()}};
    writeStationFile(station_path, {saving});
    st = run.start("zhang", &conflict);
    CHECK(st.code() == oi::StatusCode::kFailedPrecondition &&
          st.message().find("'top'") != std::string::npos &&
          st.message().find("OpenCV") != std::string::npos);
    CHECK(run.state() == RunState::kStopped && run.stationIds().empty());

    // 出错以后还能正常开始。
    writeStationFile(station_path, {station("top", "cam_a")});
    CHECK(run.start("zhang", &conflict).ok());
    CHECK(run.stationIds() == std::vector<std::string>{"top"});
    bool stopped_here = false;
    CHECK(run.stop("zhang", &stopped_here).ok() && stopped_here);
}

void testSaveImages() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    Json saving = station("top", "cam_a");
    saving["save_images"] = {
        {"when", "all"}, {"dir", (dir.path / "images").u8string()}, {"max_files", 0}};
    writeStationFile(station_path, {saving});
    auto written = std::make_shared<std::atomic<int>>(0);
    oi::station::RunManagerOptions options;
    options.station_file = station_path.u8string();
    options.keep_frames = 0;
    options.write_image = [written](const std::string& path, const oi::Image& image) {
        if (path.size() > 4 && path.compare(path.size() - 4, 4, ".png") == 0 && !image.empty()) {
            written->fetch_add(1);
        }
        return oi::Status::Ok();
    };
    oi::station::RunManager run(testRegistry(), options);
    bool conflict = false;
    CHECK(run.start("zhang", &conflict).ok());
    CHECK(waitUntil([&] { return cyclesOf(run.toJson(), 0) >= 3; }));
    bool stopped_here = false;
    CHECK(run.stop("zhang", &stopped_here).ok());
    const Json j = run.toJson();
    // 停止时写完存图队列：存下的张数就是写文件的次数。
    CHECK(j["stations"][0]["total"]["saved_images"].get<int>() == written->load());
    CHECK(written->load() >= 3);
    CHECK(j["stations"][0]["total"]["saved_images"].get<std::uint64_t>() +
              j["stations"][0]["total"]["save_dropped"].get<std::uint64_t>() ==
          cyclesOf(j, 0));
    // keep_frames 为 0：不留帧。
    std::vector<oi::station::KeptFrame> frames;
    CHECK(run.listFrames("top", &frames) && frames.empty());
}

void testSaveImageFile() {
    TempDir dir;
    const fs::path path = dir.path / fs::u8path("图.png");
    const oi::Status st = oi::station::saveImageFile(path.u8string(), makeFrame());
    if (oi::station::canSaveImages()) {
        CHECK(st.ok() && fs::is_regular_file(path));
    } else {
        CHECK(st.code() == oi::StatusCode::kUnavailable && !fs::exists(path));
    }
}

// ---------------------------------------------------------------------------
// 2. HTTP
// ---------------------------------------------------------------------------

void testRunOverHttp() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path, {station("top", "cam_a")});
    writeUsersFile(dir.path / "users.json");
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = (dir.path / "data").u8string();
    options.keep_frames = 2;
    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client cli("127.0.0.1", server.port());
    const std::string zhang = loginToken(cli, "zhang");
    const std::string wang = loginToken(cli, "wang");
    CHECK(!zhang.empty() && !wang.empty());

    // 本机不登录能看状态，不能开始；viewer 也不能。
    auto res = cli.Get("/api/v1/run");
    CHECK(res && res->status == 200);
    Json j = parseBody(res);
    CHECK(j["state"] == "stopped" && j["stations"].size() == 1 && j["stations"][0]["id"] == "top");
    checkError(cli.Post("/api/v1/run/start", "", "application/json"), 403, "PermissionDenied", "",
               "local viewer starts");
    checkError(cli.Post("/api/v1/run/start", bearer(wang), "", "application/json"), 403,
               "PermissionDenied", "", "viewer starts");
    checkError(cli.Get("/api/v1/stations/top/frames"), 404, "NotFound", "station_not_found",
               "frames before the first run");

    res = cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json");
    CHECK(res && res->status == 200);
    j = parseBody(res);
    CHECK(j["state"] == "running" && j["started_by"] == "zhang" &&
          j["stations"][0]["state"] == "running");
    checkError(cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json"), 409,
               "FailedPrecondition", "running", "start twice");
    CHECK(waitUntil([&] { return cyclesOf(parseBody(cli.Get("/api/v1/run")), 0) >= 3; }));

    // 帧的列表：留 2 帧，从新到旧。
    res = cli.Get("/api/v1/stations/top/frames");
    CHECK(res && res->status == 200);
    j = parseBody(res);
    CHECK(j["frames"].is_array() && j["frames"].size() == 2);

    // 停止：viewer 不能；工程师停下来，再停一次也是 200。
    checkError(cli.Post("/api/v1/run/stop", bearer(wang), "", "application/json"), 403,
               "PermissionDenied", "", "viewer stops");
    res = cli.Post("/api/v1/run/stop", bearer(zhang), "", "application/json");
    CHECK(res && res->status == 200);
    j = parseBody(res);
    CHECK(j["state"] == "stopped" && cyclesOf(j, 0) >= 3);
    res = cli.Post("/api/v1/run/stop", bearer(zhang), "", "application/json");
    CHECK(res && res->status == 200 && parseBody(res)["state"] == "stopped");

    // 停止以后留着的帧还能取（运行中帧换得太快，下面在停止以后查）。
    j = parseBody(cli.Get("/api/v1/stations/top/frames"));
    CHECK(j["frames"].is_array() && j["frames"].size() == 2);
    std::uint64_t seq = 0;
    if (j["frames"].size() == 2) {
        Json& f = j["frames"][0];
        seq = f["seq"].get<std::uint64_t>();
        CHECK(j["frames"][1]["seq"] == seq - 1);
        CHECK(f["frame_id"] == seq + kFirstFrameId - 1 && f["time"].is_string() &&
              f["width"] == kFrameWidth && f["height"] == kFrameHeight && f["channels"] == 1 &&
              f["depth"] == "u8");
    }
    const std::string frame_path = "/api/v1/stations/top/frames/" + std::to_string(seq);

    // 整张缩小图：max_side 16 时 k = 3，40 × 30 缩成 14 × 10，每 3 × 3 取平均（右边一列只有 1
    // 个）。
    ImageMessage m = parseImageMessage(cli.Get(frame_path + "/image?max_side=16"));
    CHECK(m.ok);
    if (m.ok) {
        CHECK(m.header["type"] == "image" && m.header["station"] == "top" &&
              m.header["seq"] == seq && m.header["frame_id"] == seq + kFirstFrameId - 1 &&
              m.header["x"] == 0 && m.header["y"] == 0 && m.header["width"] == 14 &&
              m.header["height"] == 10 && m.header["channels"] == 1 && m.header["depth"] == "u8" &&
              m.header["source_width"] == kFrameWidth && m.header["source_height"] == kFrameHeight);
        CHECK(m.pixels.size() == 14 * 10);
        int sum = 0;
        for (int y = 0; y < 3; ++y) {
            for (int x = 0; x < 3; ++x) sum += pixelAt(x, y);
        }
        CHECK(m.pixels.size() == 140 && pixel(m, 0, 0) == (sum + 4) / 9);
        CHECK(m.pixels.size() == 140 &&
              pixel(m, 13, 9) == (pixelAt(39, 27) + pixelAt(39, 28) + pixelAt(39, 29) + 1) / 3);
    }
    // 默认 max_side 1024：不用缩小。
    m = parseImageMessage(cli.Get(frame_path + "/image"));
    CHECK(m.ok && m.header["width"] == kFrameWidth && m.pixels.size() == 40 * 30);
    if (m.ok && m.pixels.size() == 40 * 30) CHECK(pixel(m, 17, 23) == pixelAt(17, 23));

    // 原图局部：超出的部分裁掉，头里是裁剪以后的位置和大小。
    m = parseImageMessage(cli.Get(frame_path + "/region?x=-5&y=28&w=10&h=10"));
    CHECK(m.ok);
    if (m.ok) {
        CHECK(m.header["type"] == "region" && m.header["x"] == 0 && m.header["y"] == 28 &&
              m.header["width"] == 5 && m.header["height"] == 2 && m.header["depth"] == "u8" &&
              m.header["source_width"] == kFrameWidth);
        CHECK(m.pixels.size() == 10);
        if (m.pixels.size() == 10) CHECK(pixel(m, 4, 1) == pixelAt(4, 29));
    }
    m = parseImageMessage(cli.Get(frame_path + "/region?x=12&y=7&w=3&h=2"));
    CHECK(m.ok && m.header["x"] == 12 && m.header["y"] == 7 && m.pixels.size() == 6);
    if (m.ok && m.pixels.size() == 6) CHECK(pixel(m, 2, 1) == pixelAt(14, 8));

    // 参数和找不到的情况。
    checkError(cli.Get(frame_path + "/region?x=40&y=0&w=1&h=1"), 400, "InvalidArgument",
               "out_of_image", "region right of the image");
    checkError(cli.Get(frame_path + "/region?x=-1&y=0&w=1&h=1"), 400, "InvalidArgument",
               "out_of_image", "region left of the image");
    checkError(cli.Get(frame_path + "/region?x=0&y=0&w=0&h=1"), 400, "InvalidArgument", "",
               "zero width");
    checkError(cli.Get(frame_path + "/region?x=0&y=0&w=2000&h=1000"), 400, "InvalidArgument", "",
               "region too large");
    checkError(cli.Get(frame_path + "/region?x=0&y=0&w=1"), 400, "InvalidArgument", "",
               "region without h");
    checkError(cli.Get(frame_path + "/region?x=a&y=0&w=1&h=1"), 400, "InvalidArgument", "",
               "region with a bad x");
    checkError(cli.Get(frame_path + "/image?max_side=15"), 400, "InvalidArgument", "",
               "max_side too small");
    checkError(cli.Get(frame_path + "/image?max_side=4097"), 400, "InvalidArgument", "",
               "max_side too large");
    checkError(cli.Get("/api/v1/stations/top/frames/abc/image"), 400, "InvalidArgument", "",
               "seq not a number");
    checkError(cli.Get("/api/v1/stations/top/frames/1/image"), 404, "NotFound", "frame_gone",
               "frame no longer kept");
    checkError(cli.Get("/api/v1/stations/nope/frames"), 404, "NotFound", "station_not_found",
               "unknown station");
    checkError(cli.Get("/api/v1/stations/nope/frames/1/region?x=0&y=0&w=1&h=1"), 404, "NotFound",
               "station_not_found", "region of an unknown station");

    // 开始失败返回那个错误码，审计日志也写。
    writeFile(station_path, "{not json");
    checkError(cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json"), 400,
               "InvalidArgument", "", "start with a broken station file");
    j = parseBody(cli.Get("/api/v1/run"));
    CHECK(j["last_error"]["code"] == "InvalidArgument");

    // 服务退出时先停止运行。
    writeStationFile(station_path, {station("top", "cam_a")});
    res = cli.Post("/api/v1/run/start", bearer(zhang), "", "application/json");
    CHECK(res && res->status == 200);
    server.stop();

    const std::vector<Json> entries = readAuditFile(dir.path / "data" / "audit.jsonl");
    std::vector<Json> runs;
    for (const auto& e : entries) {
        if (e.is_object() && e["action"].get<std::string>().rfind("run.", 0) == 0)
            runs.push_back(e);
    }
    CHECK(runs.size() == 5);
    if (runs.size() == 5) {
        CHECK(runs[0]["action"] == "run.start" && runs[0]["user"] == "zhang" &&
              runs[0]["target"] == "" && runs[0]["result"] == "ok" &&
              runs[0]["detail"]["stations"] == Json::array({"top"}));
        CHECK(runs[1]["action"] == "run.stop" && runs[1]["user"] == "zhang" &&
              !runs[1].contains("detail"));
        CHECK(runs[2]["action"] == "run.start" && runs[2]["result"] == "InvalidArgument" &&
              runs[2]["detail"]["message"].is_string());
        CHECK(runs[3]["action"] == "run.start" && runs[3]["result"] == "ok");
        CHECK(runs[4]["action"] == "run.stop" && runs[4]["user"].is_null() &&
              runs[4]["client"].is_null() && runs[4]["detail"]["reason"] == "service_exit");
    }
    CHECK(!entries.empty() && entries.back()["action"] == "service.stop");
}

void testAutoStart() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    writeFile(station_path, "{not json");
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.data_dir = (dir.path / "data").u8string();
    oi::station::StationServer server(testRegistry(), options);
    // 还没启动的服务不能开始运行。
    CHECK(server.startRun().code() == oi::StatusCode::kFailedPrecondition);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client cli("127.0.0.1", server.port());

    // 开始失败时服务照常运行。
    CHECK(server.startRun().code() == oi::StatusCode::kInvalidArgument);
    Json j = parseBody(cli.Get("/api/v1/run"));
    CHECK(j["state"] == "stopped" && j["last_error"]["code"] == "InvalidArgument");

    writeStationFile(station_path, {station("top", "cam_a")});
    CHECK(server.startRun().ok());
    j = parseBody(cli.Get("/api/v1/run"));
    CHECK(j["state"] == "running" && j["started_by"].is_null() && j["last_error"].is_null());
    CHECK(server.startRun().code() == oi::StatusCode::kFailedPrecondition);
    server.stop();

    std::vector<Json> runs;
    for (const auto& e : readAuditFile(dir.path / "data" / "audit.jsonl")) {
        if (e.is_object() && e["action"].get<std::string>().rfind("run.", 0) == 0)
            runs.push_back(e);
    }
    CHECK(runs.size() == 3);
    if (runs.size() == 3) {
        CHECK(runs[0]["result"] == "InvalidArgument" && runs[0]["user"].is_null() &&
              runs[0]["detail"]["auto_start"] == true);
        CHECK(runs[1]["result"] == "ok" && runs[1]["user"].is_null() &&
              runs[1]["client"].is_null() && runs[1]["detail"]["auto_start"] == true);
        CHECK(runs[2]["action"] == "run.stop" && runs[2]["detail"]["reason"] == "service_exit");
    }
}

// 运行记录（3.13），测试相机每四帧一个 FAIL。无 OpenCV 时用定长文件测试清理。
using namespace oi::station;
using namespace std::chrono_literals;

struct RecordFixture : RunListener {
    std::vector<Json> events;
    void onRunState(RunState, const std::string&, const oi::Status*,
                    FakeClock::TimePoint) override {}
    void onCamera(const oi::cli::CameraEvent&, const std::string&, FakeClock::TimePoint) override {}
    void onCycle(const oi::cli::CycleResult& r, FakeClock::TimePoint t) override {
        events.push_back(cycleFields(r, t));
        events.back()["outputs"] = outputsToJson(r.outputs);
    }
    TempDir dir;
    FakeClock clock;
    RunManagerOptions opts;
    fs::path db = dir.path / "records" / "records.db", images = dir.path / "images";
    Json config =
        Json::parse(fileText(fs::u8path(OI_CLI_TEST_DATA_DIR) / "live_test_pattern.json"));
    RecordFixture() {
        opts.station_file = (dir.path / "station.json").u8string();
        opts.data_dir = dir.path.u8string();
        opts.clock = clock.fn();
        auto& s = config["stations"][0];
        s["flow"] = station("x", "x")["flow"];
        s["cameras"][0]["features"][2]["value"] = "200";
        s["save_images"] = {{"when", "all"}, {"dir", "images"}, {"max_files", 0}};
        opts.write_image = [](const std::string& p, const oi::Image&) {
            writeFile(fs::u8path(p), "abc");
            return oi::Status::Ok();
        };
    }
    Json run(int n = 5, std::promise<void>* release = nullptr) {
        writeFile(fs::u8path(opts.station_file), config.dump());
        RunManager manager(testRegistry(), opts);
        bool flag = false;
        CHECK(manager.start("", &flag).ok());
        CHECK(waitUntil([&] { return cyclesOf(manager.toJson(), 0) >= static_cast<unsigned>(n); }));
        if (release) release->set_value();
        Json stats;
        CHECK(manager.takeStats(&stats) && stats[0]["interval"].contains("recorded") &&
              stats[0]["total"].contains("record_dropped"));
        CHECK(manager.stop("", &flag).ok());
        return manager.toJson()["stations"][0]["total"];
    }
    void checkImages(int keep) {
        auto rows = RecordStore::read(db);
        CHECK(static_cast<int>(rows.size()) > keep);
        for (const auto& row : rows) CHECK(row["image"].is_null() == (keep-- <= 0));
    }
};

void testCycles() {
    RecordFixture f;
    f.opts.listener = &f;
    if (canSaveImages()) f.opts.write_image = saveImageFile;
    f.config["stations"][0]["save_images"] = {{"when", "ng"}, {"ok_every", 10}, {"dir", "images"}};
    auto total = f.run(300);
    CHECK(total["recorded"] == f.events.size() && total["record_dropped"] == 0);
    int ok = 0;
    for (auto& event : f.events) {
        auto id = event["seq"].get<int>();
        auto row = RecordStore::read(f.db, id).at(0);
        bool save = event["outcome"] == "fail" || ok++ % 10 == 0;
        auto verdict = event["outcome"] == "fail" ? oi::cli::CycleOutcome::kFail
                                                  : oi::cli::CycleOutcome::kPass;
        auto name = oi::cli::formatLiveImageFileName(f.clock.now(), "pattern", id, verdict);
        CHECK(fs::exists(f.images / name) == save);
        event["id"] = id;
        event["image"] =
            save ? Json{{"width", 160}, {"height", 120}, {"channels", 1}, {"depth", "u8"}}
                 : Json(nullptr);
        for (auto it = event.begin(); it != event.end(); ++it)
            CHECK(row.at(it.key()) == it.value());
    }
}

void testIdleCleanup() {
    RecordFixture f;
    f.run();
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(f.db.u8string().c_str(), &db) == SQLITE_OK);
    const char* sql =
        "WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<4096) "
        "INSERT INTO records(time_ms) SELECT (SELECT max(time_ms) FROM records) FROM n";
    CHECK(sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);
    int scans = 0;
    f.opts.records.age_scan = [&](int steps) {
        ++scans;
        if (steps) std::cerr << "unexpected full scan: " << steps << " steps\n";
        CHECK(steps == 0);
    };
    f.run();
    CHECK(scans == 2);
}

void testRetention() {
    for (bool by_size : {false, true}) {
        RecordFixture f;
        if (by_size)
            f.opts.records.image_max_bytes = 6;
        else
            f.config["stations"][0]["save_images"]["max_files"] = 2;
        f.run();
        f.checkImages(2);
        CHECK(std::distance(fs::directory_iterator(f.images), fs::directory_iterator()) == 2);
    }
    RecordFixture f;
    auto first = f.run()["cycles"].get<int>();
    f.config["stations"][0].erase("save_images");
    f.clock.advance(31 * 24h);
    auto second = f.run()["cycles"].get<int>();
    f.checkImages(0);
    CHECK(fs::is_empty(f.images) && RecordStore::read(f.db, 1).size() == 1);
    f.clock.advance(91 * 24h);
    f.run();
    CHECK(RecordStore::read(f.db).back()["id"] == first + second + 1);
}

void testRecordRecovery() {
    RecordFixture f;
    fs::create_directories(f.db.parent_path());
    const std::string bad(256, '?');
    for (auto ext : {"", "-wal", "-shm"}) writeFile(fs::u8path(f.db.u8string() + ext), bad);
    f.run();
    int preserved = 0;
    for (auto& p : fs::directory_iterator(f.db.parent_path()))
        if (p.path().filename().u8string().find(".corrupt-") != std::string::npos &&
            fileText(p.path()) == bad)
            ++preserved;
    CHECK(preserved == 3 && RecordStore::read(f.db).back()["id"] == 1);
    RecordFixture blocked;
    blocked.config["stations"][0].erase("save_images");
    blocked.opts.station_file = (f.dir.path / "other.json").u8string();
#ifndef _WIN32
    fs::permissions(blocked.dir.path, fs::perms::owner_read | fs::perms::owner_exec);
#endif
    // Windows 或 root 仍可写时，用同名普通文件阻止建目录，仍然检查丢弃计数。
    std::ofstream(blocked.db.parent_path()) << "blocked";
    auto t = blocked.run();
    CHECK(t["cycles"] == t["record_dropped"] && t["recorded"] == 0);
#ifndef _WIN32
    fs::permissions(blocked.dir.path, fs::perms::owner_all);
#endif
}

void testFullRecordQueue() {
    RecordFixture f;
    f.config["stations"][0].erase("save_images");
    f.opts.records.capacity = 2;
    std::promise<void> release;
    auto gate = release.get_future().share();
    f.opts.records.before_write = [gate] { gate.wait(); };
    auto t = f.run(30, &release);
    CHECK(t["recorded"] == RecordStore::read(f.db).size() && t["recorded"] > 0 &&
          t["record_dropped"] > 0 &&
          t["cycles"] == t["record_dropped"].get<int>() + t["recorded"].get<int>());
}

}  // namespace

int main() {
    testRegistry();
    testStartAndStop();
    testStartErrors();
    testSaveImages();
    testSaveImageFile();
    testRunOverHttp();
    testAutoStart();
    oi::PluginLoader loader;
    CHECK(loader.load(OI_TEST_PATTERN_PLUGIN_PATH, testRegistry()).ok());
    testCycles();
    testIdleCleanup();
    testRetention();
    testRecordRecovery();
    testFullRecordQueue();
    const int failures = g_failures.load();
    if (failures == 0) {
        std::cout << "all oi_station run tests passed\n";
    } else {
        std::cerr << failures << " check(s) failed\n";
    }
    return failures;
}
