// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 拍照信号的接口（docs/api/service-api.md 3.27，任务 034）：真的服务加测试相机
// acquire.test_pattern， 查接口的返回、WebSocket 的 cycle 和 trigger_missed 消息、GET /api/v1/run
// 里的字段。等信号、丢旧图、 断线这些由 tests/cli/test_live_trigger.cpp 测。
#include <chrono>
#include <cstdint>
#include <string>

#include "multi_test.h"
#include "run_test_support.h"
#include "station_server.h"

#ifndef OI_TEST_PATTERN_PLUGIN_PATH
#error "OI_TEST_PATTERN_PLUGIN_PATH must be defined by CMake"
#endif

namespace {

using namespace station_test;
using namespace oi::station;

Json patternStation(const std::string& id, const std::string& camera, const std::string& trigger,
                    const std::string& exposure_us, int grab_timeout_ms) {
    Json s = station(id, camera);
    s["grab_timeout_ms"] = grab_timeout_ms;
    s["cameras"][0]["driver"] = "acquire.test_pattern";
    s["cameras"][0]["trigger"] = trigger;
    s["cameras"][0]["features"] = Json::array(
        {{{"name", "ExposureTime"}, {"value", exposure_us}}, {{"name", "Width"}, {"value", "64"}}});
    return s;
}

void testMultiHttp() {
    TempDir dir;
    StationServerOptions opts;
    opts.station_file = (dir.path / "station.json").u8string();
    opts.data_dir = dir.path.u8string();
    opts.users_file = (dir.path / "users.json").u8string();
    writeUsersFile(dir.path / "users.json");
    auto config = multiStation(dir.path);
    config["stations"][0]["save_images"] = {{"when", "all"}, {"dir", "images"}};
    writeFile(dir.path / "station.json", config.dump());
    opts.keep_frames = 1;
    opts.write_image = [](const std::string& path, const oi::Image& im) {
        std::string pgm =
            "P5 " + std::to_string(im.width) + " " + std::to_string(im.height) + " 255\n";
        pgm.append(static_cast<std::size_t>(im.width) * im.height,
                   path.find(".top.") != std::string::npos ? 'T' : 'S');
        writeFile(fs::u8path(path), pgm);
        return oi::Status::Ok();
    };
    StationServer server(testRegistry(), opts);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client client("127.0.0.1", server.port());
    const auto eng = bearer(loginToken(client, "zhang"));
    auto ws = connectEvents(server.port());
    CHECK(ws->connect());
    CHECK(ws->send(
        R"({"type":"hello","subscribe":{"stations":["box"],"preview":{"max_side":64,"max_fps":30}}})"));
    CHECK(nextMessageOfType(*ws, "welcome")["run"]["stations"][0]["cameras"].size() == 2);
    CHECK(client.Post("/api/v1/stations/box/trigger", eng)->status == 409);
    auto stopped = nextMessageOfType(*ws, "trigger_missed");
    CHECK(stopped["reason"] == "not_running" && stopped["missing"] == Json::array());
    CHECK(client.Post("/api/v1/run/start", eng)->status == 200);
    auto station = [&] { return parseBody(client.Get("/api/v1/run", eng)).at("stations").at(0); };
    CHECK(waitUntil([&] { return station()["trigger_ready"] == true; }));
    CHECK(station()["pairing"].is_null());
    auto camera = nextMessageOfType(*ws, "camera");
    CHECK(camera["input"] == "top" && camera["station"] == "box");
    for (int i : {1, 2}) {
        CHECK(client.Post("/api/v1/stations/box/trigger", eng)->status == 200);
        auto cycle = nextMessageOfType(*ws, "cycle");
        CHECK(cycle["seq"] == i && cycle["images"].size() == 2);
        CHECK(cycle["outputs"]["count.measurements"]["input"] == "side");
        CHECK(cycle["outputs"]["primary.measurements"]["input"] == "top");
        if (i == 1)
            for (auto& input : {"top", "side"}) {
                auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                std::string data;
                httplib::ws::ReadResult type;
                do {
                    type = readUntil(*ws, &data, deadline);
                } while (type == httplib::ws::Text);
                CHECK(type == httplib::ws::Binary);
                auto img = parseImageBytes(data);
                CHECK(img.ok && img.header["input"] == input && img.header["seq"] == 1);
            }
    }
    CHECK(client.Post("/api/v1/run/stop", eng)->status == 200);
    const std::string frames = "/api/v1/stations/box/frames";
    auto list = parseBody(client.Get(frames, eng))["frames"];
    CHECK(list.size() == 1 && list[0]["seq"] == 2 && list[0]["images"][1]["input"] == "side");
    const std::string record = "/api/v1/records/2";
    for (auto& path : {frames + "/2", record}) {
        auto primary = parseImageMessage(client.Get(path + "/image?max_side=32", eng));
        CHECK(primary.ok && primary.header["input"] == "top");
        auto side = parseImageMessage(client.Get(path + "/region?input=side&x=0&y=0&w=4&h=4", eng));
        CHECK(side.ok && side.header["input"] == "side");
        if (path == record && side.ok) CHECK(side.pixels[0] == 'S');
        checkError(client.Get(path + "/image?input=absent&max_side=32", eng), 404, "NotFound",
                   "input_not_found", "absent");
    }
    auto row = parseBody(client.Get(record, eng)).at("record");
    CHECK(row["images"].size() == 2 && row["outputs"]["count.measurements"]["input"] == "side");
    for (auto& item : fs::directory_iterator(dir.path / "images"))
        if (item.path().u8string().find(".side.png") != std::string::npos) fs::remove(item.path());
    checkError(client.Get(record + "/image?input=top&max_side=32", eng), 404, "NotFound",
               "image_gone", "partial");
    server.stop();
}
void testMultiTry() {
    TempDir dir;
    StationServerOptions opts;
    auto cfg = multiStation(dir.path);
    cfg["stations"][0]["save_images"] = {{"when", "all"}, {"dir", "images"}};
    const auto config = dir.path / "station.json";
    writeFile(config, cfg.dump());
    opts.station_file = config.u8string();
    opts.data_dir = dir.path.u8string();
    opts.users_file = (dir.path / "users.json").u8string();
    writeUsersFile(dir.path / "users.json");
    std::atomic<int> decodes{0};
    opts.on_record_decode = [&] { ++decodes; };
    opts.write_image = [](const std::string& path, const oi::Image& im) {
        std::string pgm =
            "P5 " + std::to_string(im.width) + " " + std::to_string(im.height) + " 255\n";
        for (int y = 0; y < im.height; ++y)
            pgm.append(reinterpret_cast<const char*>(im.data.get() +
                                                     static_cast<std::size_t>(y) * im.stride),
                       im.width);
        writeFile(fs::u8path(path), pgm);
        return oi::Status::Ok();
    };
    StationServer server(testRegistry(), opts);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client c("127.0.0.1", server.port());
    auto eng = bearer(loginToken(c, "zhang"));
    CHECK(c.Post("/api/v1/run/start", eng)->status == 200);
    auto state = [&] { return parseBody(c.Get("/api/v1/run", eng)).at("stations").at(0); };
    CHECK(waitUntil([&] { return state()["trigger_ready"] == true; }));
    CHECK(c.Post("/api/v1/stations/box/trigger", eng)->status == 200);
    CHECK(waitUntil([&] { return state()["total"]["cycles"] == 1; }));
    CHECK(c.Post("/api/v1/run/stop", eng)->status == 200);
    const std::string base = "/api/v1/stations/box/flow/";
    auto attempt = [&](const Json& image) {
        return c.Post(base + "try", eng, Json{{"image", image}}.dump(), "application/json");
    };
    auto replay = [&] {
        auto res = c.Post(base + "replay", eng, R"({"records":{"ids":[1]}})", "application/json");
        CHECK(res && res->status == 202);
        return parseBody(res).at("replay");
    };
    auto upload = [&](int n) {
        auto res = c.Post(
            "/api/v1/samples?name=image.pgm", eng,
            "P5 " + std::to_string(n) + " 1 255\n" + std::string(static_cast<std::size_t>(n), 'x'),
            "application/octet-stream");
        return parseBody(res).at("sample").at("id");
    };
    const auto top = upload(10), side = upload(13);
    const Json samples = {{"samples", {{"side", side}, {"top", top}}}};
    const Json record = {{"record", 1}}, frame = {{"frame", 1}};
    for (auto& image : {samples, record, frame}) {
        auto res = attempt(image);
        CHECK(res && res->status == 200);
        auto j = parseBody(res);
        CHECK(j["nodes"][0]["input"] == "side" && j["nodes"][1]["input"] == "top");
        auto photos = j["image"]["images"];
        CHECK(photos.size() == 2 && photos[0]["input"] == "top" && photos[1]["input"] == "side");
        if (image == samples)
            CHECK(photos[1]["width"] == 13 && photos[1]["sample"] == side &&
                  j["image"]["width"] == 10);
    }
    CHECK(decodes == 2);
    for (auto name : {"side", "top", "side"}) {
        auto response =
            c.Get(std::string("/api/v1/records/1/image?max_side=32&input=") + name, eng);
        CHECK(response && response->status == 200);
    }
    CHECK(decodes == 2);
    auto progress = replay();
    auto url = base + "replay/" + progress["id"].dump();
    CHECK(waitUntil([&] {
        progress = parseBody(c.Get(url, eng))["replay"];
        return progress["state"] == "done";
    }));
    CHECK(progress["done"] == 1 && progress["errors"] == 0 && progress["changed"] == 0);
    checkError(attempt({{"sample", top}}), 400, "InvalidArgument", "images_mismatch",
               "single sample");
    checkError(attempt({{"samples", {{"top", top}}}}), 400, "InvalidArgument", "images_mismatch",
               "missing");
    auto original = Json::parse(fileText(dir.path / "multi.json"));
    for (bool rename : {true, false}) {
        auto changed = cfg;
        auto& cameras = changed["stations"][0]["cameras"];
        auto flow = original;
        if (rename) {
            cameras[1]["input"] = "rear";
            flow["inputs"][1]["name"] = "rear";
            flow["nodes"][0]["inputs"]["image"] = "input.rear";
        } else {
            auto extra = cameras[1];
            extra["input"] = "rear";
            extra["id"] = "pattern-3";
            cameras.push_back(extra);
            flow["inputs"].push_back({{"name", "rear"}, {"type", "Image"}});
        }
        writeFile(config, changed.dump());
        writeFile(dir.path / "multi.json", flow.dump());
        for (auto& image : {record, frame, samples})
            checkError(attempt(image), 400, "InvalidArgument", "images_mismatch", "changed");
        progress = replay();
        CHECK(progress["skipped"] == 1 && progress["total"] == 0 && progress["state"] == "done");
    }
    server.stop();
}

void testTrigger() {
    TempDir dir;
    StationServerOptions opts;
    opts.station_file = (dir.path / "station.json").u8string();
    opts.data_dir = dir.path.u8string();
    opts.users_file = (dir.path / "users.json").u8string();
    writeUsersFile(dir.path / "users.json");
    writeStationFile(dir.path / "station.json",
                     {patternStation("top", "pattern-1", "command", "500000", 10000),
                      patternStation("side", "pattern-2", "camera", "5000", 100),
                      patternStation("dark", "pattern-3", "command", "5000000", 50),
                      patternStation("off", "pattern-99", "command", "5000", 100)});
    StationServer server(testRegistry(), opts);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client cli("127.0.0.1", server.port());
    const auto eng = bearer(loginToken(cli, "zhang"));
    const auto viewer = bearer(loginToken(cli, "wang"));
    const auto shoot = [&](const std::string& id, const httplib::Headers& who) {
        return cli.Post("/api/v1/stations/" + id + "/trigger", who);
    };
    const auto stations = [&] { return parseBody(cli.Get("/api/v1/run", viewer))["stations"]; };

    auto ws = connectEvents(server.port());
    CHECK(ws->connect());
    CHECK(ws->send(R"({"type": "hello", "subscribe": {"stations": ["top", "dark", "off"]}})"));
    CHECK(nextMessageOfType(*ws, "welcome")["run"]["stations"][0]["trigger"] == "command");
    const auto missed = [&](const std::string& id, const Json& trigger_id, const char* reason) {
        const Json m = nextMessageOfType(*ws, "trigger_missed");
        CHECK(m["station"] == id);
        CHECK(m["trigger_id"] == trigger_id);
        CHECK(m["reason"] == reason);
        CHECK(!m.contains("missing"));
        CHECK(m["time"].is_string());
    };

    // 没在运行。
    checkError(shoot("top", {}), 403, "PermissionDenied", "", "no token");
    checkError(shoot("top", viewer), 403, "PermissionDenied", "", "viewer");
    checkError(shoot("nope", eng), 404, "NotFound", "station_not_found", "unknown station");
    checkError(shoot("top", eng), 409, "FailedPrecondition", "not_running", "stopped");
    missed("top", nullptr, "not_running");
    Json rows = stations();
    CHECK(rows[0]["trigger"] == "command" && rows[0]["trigger_ready"] == false);
    CHECK(rows[1]["trigger"] == "camera" && rows[1]["trigger_ready"].is_null());

    // 一个信号一件。
    CHECK(cli.Post("/api/v1/run/start", eng)->status == 200);
    CHECK(waitUntil([&] { return stations()[0]["trigger_ready"] == true; }));
    CHECK(stations()[1]["trigger_ready"].is_null());
    CHECK(cli.Put("/api/v1/stations/top/part", eng, R"({"part_id": "A"})", "application/json"));
    auto res = shoot("top", eng);
    CHECK(res && res->status == 200);
    CHECK(parseBody(res) == Json({{"station", "top"}, {"trigger_id", 1}}));
    CHECK(cli.Put("/api/v1/stations/top/part", eng, R"({"part_id": "B"})", "application/json"));
    checkError(shoot("top", eng), 409, "FailedPrecondition", "busy", "busy");
    CHECK(stations()[0]["trigger_ready"] == false);
    missed("top", nullptr, "busy");
    Json cycle = nextMessageOfType(*ws, "cycle");
    CHECK(cycle["station"] == "top" && cycle["seq"] == 1 && cycle["trigger_id"] == 1);
    // 信号以后写的编号是下一件的。
    CHECK(cycle["part_id"] == "A");
    CHECK(waitUntil([&] { return stations()[0]["trigger_ready"] == true; }));
    CHECK(shoot("top", eng)->status == 200);
    cycle = nextMessageOfType(*ws, "cycle");
    CHECK(cycle["seq"] == 2 && cycle["trigger_id"] == 2 && cycle["part_id"] == "B");

    // 拍不成的几种。
    checkError(shoot("side", eng), 409, "FailedPrecondition", "not_command", "free running");
    checkError(shoot("off", eng), 409, "FailedPrecondition", "not_ready", "no camera");
    missed("off", nullptr, "not_ready");
    CHECK(waitUntil([&] { return stations()[2]["trigger_ready"] == true; }));
    CHECK(shoot("dark", eng)->status == 200);
    missed("dark", 3, "no_image");

    CHECK(waitUntil([&] { return cyclesOf(parseBody(cli.Get("/api/v1/run")), 1) >= 3; }));
    CHECK(cli.Post("/api/v1/run/stop", eng)->status == 200);
    rows = stations();
    CHECK(rows[0]["trigger_ready"] == false);
    CHECK(rows[0]["total"]["cycles"] == 2 && rows[0]["total"]["missed_triggers"] == 1);
    CHECK(rows[1]["total"]["missed_triggers"] == 0);
    CHECK(rows[2]["total"]["cycles"] == 0 && rows[2]["total"]["missed_triggers"] == 1);
    CHECK(rows[3]["total"]["missed_triggers"] == 1);
    checkError(shoot("top", eng), 409, "FailedPrecondition", "not_running", "stopped again");

    // 编号重新开始运行以后接着数。
    CHECK(cli.Post("/api/v1/run/start", eng)->status == 200);
    CHECK(waitUntil([&] { return stations()[0]["trigger_ready"] == true; }));
    CHECK(parseBody(shoot("top", eng))["trigger_id"] == 4);
    // 停止运行时正在拍的那一件也有答复。
    CHECK(cli.Post("/api/v1/run/stop", eng)->status == 200);
    missed("top", nullptr, "not_running");
    missed("top", 4, "not_ready");

    // 给信号不进审计日志。
    for (const auto& entry : readAuditFile(dir.path / "audit.jsonl"))
        CHECK(entry["action"].get<std::string>().find("trigger") == std::string::npos);
    server.stop();
}

}  // namespace

int main() {
    oi::PluginLoader loader;
    CHECK(loader.load(OI_TEST_PATTERN_PLUGIN_PATH, testRegistry()).ok());
    RUN_TEST(testTrigger);
    RUN_TEST(testMultiHttp);
    RUN_TEST(testMultiTry);
    if (g_failures == 0) std::cout << "all trigger tests passed\n";
    return g_failures == 0 ? 0 : 1;
}
