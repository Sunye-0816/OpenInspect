// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 名字的规则和上传大文件（docs/api/service-api.md 3.17）的测试。退出码 = 失败的检查数。
// 1. 名字的规则。
// 2. UploadStore：编号、同时收几个、磁盘不够、没收全、过期、重启后清掉。
// 3. 起服务调接口：上传、丢掉、角色、正文的上限；没有的资源不收正文。
#include <httplib.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

#include "entry_name.h"
#include "run_test_support.h"
#include "station_server.h"
#include "upload_store.h"

namespace {

using namespace station_test;
using oi::station::isValidEntryName;
using oi::station::Upload;
using oi::station::UploadStore;

const std::string kOctet = "application/octet-stream";

std::size_t entriesIn(const fs::path& dir) {
    std::error_code ec;
    std::size_t n = 0;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) ++n;
    return n;
}

void testNames() {
    for (const std::string& name :
         {std::string("零件A-第3版"), std::string("a"), std::string("my model (2)"),
          std::string("v1.2"), std::string(64, 'x'), std::string("console"), std::string("com10"),
          std::string("comx"), std::string("nul-1")}) {
        CHECK(isValidEntryName(name));
        if (!isValidEntryName(name)) std::cerr << "  (rejected " << name << ")\n";
    }
    std::string long_chinese;
    for (int i = 0; i < 67; ++i) long_chinese += "零";  // 201 字节
    for (const std::string& name : {std::string(),
                                    std::string("."),
                                    std::string(".."),
                                    std::string(".hidden"),
                                    std::string("a."),
                                    std::string(" a"),
                                    std::string("a "),
                                    std::string("a/b"),
                                    std::string("a\\b"),
                                    std::string("a:b"),
                                    std::string("a*"),
                                    std::string("a?"),
                                    std::string("\"a\""),
                                    std::string("<a>"),
                                    std::string("a|b"),
                                    std::string("a\nb"),
                                    std::string("a\x7f"),
                                    std::string("a\0b", 3),
                                    std::string("\xff"),
                                    std::string(65, 'x'),
                                    std::string("CON"),
                                    std::string("nul.txt"),
                                    std::string("Com1"),
                                    std::string("lpt9.onnx"),
                                    std::string("COM\xC2\xB9"),
                                    std::string("aux .x"),
                                    long_chinese}) {
        CHECK(!isValidEntryName(name));
        if (isValidEntryName(name)) std::cerr << "  (accepted " << name << ")\n";
    }
    CHECK(oi::station::foldEntryName("零件A-Z") == "零件a-z");
}

void testUploadStore() {
    TempDir dir;
    FakeClock clock;
    std::uint64_t free_bytes = 1000;
    oi::station::UploadStoreOptions options;
    options.dir = (dir.path / "uploads").u8string();
    options.max_active = 2;
    options.keep_free_bytes = 100;
    options.clock = clock.fn();
    options.free_bytes = [&] { return free_bytes; };
    UploadStore store(options);
    std::string reason;

    std::unique_ptr<UploadStore::Receiver> a, b, c;
    CHECK(store.begin("a.onnx", "zhang", 6, &a, &reason).ok());
    CHECK(a->write("abc", 3).ok() && a->write("def", 3).ok());
    Upload upload;
    CHECK(a->finish(&upload).ok());
    a.reset();
    CHECK(upload.id.size() == 16 && upload.name == "a.onnx" && upload.uploaded_by == "zhang");
    CHECK(upload.size_bytes == 6 && fileText(fs::u8path(upload.path)) == "abcdef");
    Upload found;
    CHECK(store.find(upload.id, &found) && found.path == upload.path);
    CHECK(!store.find("0000000000000000", &found) && !store.find("", &found));

    // 同时最多 2 个；放掉一个以后又能收。没收全的不留文件。
    CHECK(store.begin("", "", 5, &a, &reason).ok() && store.begin("", "", 5, &b, &reason).ok());
    oi::Status st = store.begin("", "", 5, &c, &reason);
    CHECK(st.code() == oi::StatusCode::kUnavailable && reason == "too_many_uploads");
    CHECK(a->write("abc", 3).ok() && !a->finish(&found).ok());
    a.reset();
    b.reset();
    CHECK(entriesIn(dir.path / "uploads") == 1);

    // 盘上放不下：正在收的也算。
    CHECK(store.begin("", "", 500, &a, &reason).ok());
    st = store.begin("", "", 401, &b, &reason);
    CHECK(st.code() == oi::StatusCode::kFailedPrecondition && reason == "disk_full");
    CHECK(store.begin("", "", 400, &b, &reason).ok() && reason.empty());
    a.reset();
    b.reset();
    CHECK(store.begin("", "", 901, &a, &reason).code() == oi::StatusCode::kFailedPrecondition);

    // 过一天删掉；删掉以后再删没关系。
    clock.advance(std::chrono::hours(24));
    store.sweep();
    CHECK(store.find(upload.id, &found));
    clock.advance(std::chrono::seconds(1));
    store.sweep();
    CHECK(!store.find(upload.id, &found) && entriesIn(dir.path / "uploads") == 0);
    store.remove(upload.id);

    // 服务重启：编号作废，剩下的文件删掉。
    writeFile(dir.path / "uploads" / "leftover", "x");
    store.clear();
    CHECK(entriesIn(dir.path / "uploads") == 0);
    CHECK(oi::station::freeDiskBytes(
              (dir.path / fs::u8path("没有") / fs::u8path("这个目录")).u8string()) > 0);
}

void testServer() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path, {station("top", "cam_a")});
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";
    fs::create_directories(data_dir / "uploads");
    writeFile(data_dir / "uploads" / "old", "x");
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();
    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    CHECK(entriesIn(data_dir / "uploads") == 0);
    httplib::Client cli("127.0.0.1", server.port());
    const httplib::Headers eng = bearer(loginToken(cli, "zhang"));
    const httplib::Headers viewer = bearer(loginToken(cli, "wang"));
    const std::string uploads = "/api/v1/uploads";

    // 上传：角色、正文。
    checkError(cli.Post(uploads, viewer, "x", kOctet), 403, "PermissionDenied", "", "viewer");
    checkError(cli.Post(uploads, eng, "{}", "application/json"), 415, "InvalidArgument", "",
               "json");
    checkError(cli.Post(uploads, eng, "", kOctet), 400, "InvalidArgument", "", "empty");
    checkError(cli.Post(uploads + "?name=%FF", eng, "x", kOctet), 400, "InvalidArgument", "",
               "bad name");
    const auto never_sent = [](std::size_t, std::size_t, httplib::DataSink&) { return false; };
    checkError(cli.Post(uploads, eng, (std::size_t{2} << 30) + 1, never_sent, kOctet), 413,
               "InvalidArgument", "", "over 2 GiB");
    auto res = cli.Post(uploads + "?name=model.onnx", eng, "x", kOctet);
    Json j = parseBody(res)["upload"];
    CHECK(res && res->status == 200 && j["name"] == "model.onnx" && j["size_bytes"] == 1 &&
          j["uploaded_by"] == "zhang" && j["time"].is_string());
    for (int i = 0; i < 2; ++i) {
        res = cli.Delete(uploads + "/" + j["id"].get<std::string>(), eng);
        CHECK(res && res->status == 204);
    }
    CHECK(entriesIn(data_dir / "uploads") == 0);

    // 没有的资源、不能用的方法：不收正文，没登录也一样。
    checkError(cli.Post("/api/v1/nothing", std::size_t{1} << 30, never_sent, kOctet), 404,
               "NotFound", "", "no resource");
    checkError(cli.Post("/api/v1/info", std::size_t{1} << 30, never_sent, kOctet), 405,
               "InvalidArgument", "method_not_allowed", "no method");

    // 比样图的上限大的也收得下，内容不变。
    std::string big(std::size_t{65} * 1024 * 1024, '\0');
    for (std::size_t i = 0; i < big.size(); i += 4096) big[i] = static_cast<char>(i / 4096);
    res = cli.Post(uploads, eng, big, kOctet);
    j = parseBody(res)["upload"];
    CHECK(res && res->status == 200 && j["name"] == "" && j["size_bytes"] == big.size());
    CHECK(fileText(data_dir / "uploads" / j.value("id", "")) == big);
    server.stop();
}

}  // namespace

int main() {
    testNames();
    testUploadStore();
    testServer();
    if (g_failures.load() == 0) std::cout << "all oi_station upload tests passed\n";
    return g_failures.load();
}
