// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 样图（docs/api/service-api.md 3.12）的测试。退出码 = 失败的检查数。
// 1. SampleStore：编号、从新到旧、和取出来的共享像素、删除、按张数和字节数丢掉最早传的。
// 2. 起服务调接口：上传（角色、Content-Type、名字、坏图、太大）、列出、整张缩小图和原图局部的
//    二进制头、删除、满 16 张丢最早的；正文要带 Content-Length（分块传输 411）、按资源查上限
//    （样图 64 MiB、别的 8 MiB，413）；上传、删除不写审计日志。在样图上试跑在 test_try.cpp。
#include <httplib.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "run_test_support.h"
#include "sample_store.h"
#include "station_server.h"

#if defined(OI_TEST_WITH_OPENCV)
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#endif

namespace {

using namespace station_test;
using oi::station::Sample;
using oi::station::SampleStore;

Sample sampleOf(int width, int height, oi::PixelDepth depth = oi::PixelDepth::kU8) {
    Sample s;
    s.image = oi::Image::allocate(width, height, 1, depth);
    return s;
}

std::vector<std::uint64_t> idsOf(const std::vector<Sample>& list) {
    std::vector<std::uint64_t> ids;
    for (const auto& s : list) ids.push_back(s.id);
    return ids;
}

using Ids = std::vector<std::uint64_t>;

void testStore() {
    SampleStore store(3, 100);  // 最多 3 张、100 字节
    CHECK(store.add(sampleOf(5, 2)).id == 1);
    Sample second = sampleOf(5, 2);
    second.id = 77;  // 编号由 SampleStore 给
    second.name = "b.pgm";
    const Sample added = store.add(second);
    CHECK(added.id == 2 && added.name == "b.pgm");
    CHECK(idsOf(store.list()) == (Ids{2, 1}));
    CHECK(store.totalBytes() == 20);

    Sample found;
    CHECK(store.find(2, &found) && found.name == "b.pgm" && found.image.width == 5);
    CHECK(found.image.data.get() == added.image.data.get());  // 不拷贝像素
    CHECK(!store.find(3, &found) && !store.find(0, &found));

    // 第 4 张挤掉最早的。
    store.add(sampleOf(5, 2));
    store.add(sampleOf(5, 2));
    CHECK(idsOf(store.list()) == (Ids{4, 3, 2}));
    // 80 字节的进来：丢到张数和字节数都放得下（20 + 80 = 100）。
    CHECK(store.add(sampleOf(8, 10)).id == 5);
    CHECK(idsOf(store.list()) == (Ids{5, 4, 3}) && store.totalBytes() == 100);
    // 16 位的一个样本算 2 字节：5 × 2 × 2 = 20，要丢掉两张。
    CHECK(oi::station::sampleBytes(sampleOf(5, 2, oi::PixelDepth::kU16).image) == 20);
    store.add(sampleOf(5, 2, oi::PixelDepth::kU16));
    CHECK(idsOf(store.list()) == (Ids{6, 5}) && store.totalBytes() == 100);
    // 一张就超过上限：丢光别的，只留它。
    store.add(sampleOf(11, 10));
    CHECK(idsOf(store.list()) == (Ids{7}) && store.totalBytes() == 110);

    store.remove(7);
    store.remove(7);  // 本来就不在
    store.remove(999);
    CHECK(store.list().empty() && store.totalBytes() == 0);
    CHECK(store.add(sampleOf(1, 1)).id == 8);  // 编号不重用
}

// 8 位灰度 PGM（P5）。
std::string pgm(int width, int height, const std::string& pixels) {
    return "P5 " + std::to_string(width) + " " + std::to_string(height) + " 255\n" + pixels;
}

// 16 位彩色 PPM（P6）：rgb 按行、每个像素 R、G、B，每个值两个字节、高位在前。
std::string ppm16(int width, int height, const std::vector<int>& rgb) {
    std::string out = "P6 " + std::to_string(width) + " " + std::to_string(height) + " 65535\n";
    for (int v : rgb) {
        out.push_back(static_cast<char>(v >> 8));
        out.push_back(static_cast<char>(v & 0xff));
    }
    return out;
}

int pixel16(const ImageMessage& m, int x, int y, int c) {
    const auto width = m.header["width"].get<std::size_t>();
    const auto channels = m.header["channels"].get<std::size_t>();
    const std::size_t i =
        (static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x)) * channels +
        static_cast<std::size_t>(c);
    return static_cast<unsigned char>(m.pixels[2 * i]) |
           (static_cast<unsigned char>(m.pixels[2 * i + 1]) << 8);
}

// 上传成功时返回样图编号，失败时返回 0。
std::uint64_t uploadedId(const httplib::Result& res) {
    const Json j = parseBody(res);
    if (!res || res->status != 200 || !j.contains("sample")) return 0;
    return j["sample"].value("id", std::uint64_t{0});
}

std::vector<std::string> keysOf(const Json& j) {
    std::vector<std::string> keys;
    for (const auto& item : j.items()) keys.push_back(item.key());
    return keys;
}

void testServer() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path, {station("top", "cam_a")});
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();

    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client cli("127.0.0.1", server.port());
    const std::string zhang = loginToken(cli, "zhang");
    const std::string wang = loginToken(cli, "wang");
    CHECK(!zhang.empty() && !wang.empty());
    const httplib::Headers eng = bearer(zhang);
    const std::string octet = "application/octet-stream";
    const std::string samples = "/api/v1/samples";
    const std::size_t audit_lines = readAuditFile(data_dir / "audit.jsonl").size();
    // 4 × 3，第一行 0、16、32、48，往下每行加 1。
    std::string gray;
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 4; ++x) gray.push_back(static_cast<char>(x * 16 + y));
    }
    const std::string gray_pgm = pgm(4, 3, gray);

    // 角色：engineer 才能传。正文要是 application/octet-stream。
    checkError(cli.Post(samples, gray_pgm, octet), 403, "PermissionDenied", "", "local viewer");
    checkError(cli.Post(samples, bearer(wang), gray_pgm, octet), 403, "PermissionDenied", "",
               "viewer");
    checkError(cli.Post(samples, eng, gray_pgm, "application/json"), 415, "InvalidArgument", "",
               "json body");

    // 传一张 PGM：名字是 URL 编码的 UTF-8。
    auto res = cli.Post(samples + "?name=%E9%9B%B6%E4%BB%B6_0012.pgm", eng, gray_pgm, octet);
    CHECK(res && res->status == 200);
    Json j = parseBody(res);
    const Json first = j["sample"];
    CHECK(keysOf(first) == (std::vector<std::string>{"id", "name", "width", "height", "channels",
                                                     "depth", "uploaded_by", "time"}));
    CHECK(first["id"] == 1 && first["name"] == "零件_0012.pgm" && first["width"] == 4 &&
          first["height"] == 3 && first["channels"] == 1 && first["depth"] == "u8" &&
          first["uploaded_by"] == "zhang" && first["time"].is_string());
    // 16 位彩色 PPM：留 16 位。没给名字时为空。
    res = cli.Post(samples, eng, ppm16(2, 1, {1000, 2000, 3000, 4000, 5000, 65535}), octet);
    j = parseBody(res);
    CHECK(res && res->status == 200 && j["sample"]["id"] == 2 && j["sample"]["name"] == "");
    CHECK(j["sample"]["channels"] == 3 && j["sample"]["depth"] == "u16");

    // 认不出来、坏了、解码后太大、名字不对。
    checkError(cli.Post(samples, eng, "hello", octet), 400, "InvalidArgument", "bad_image",
               "not an image");
    checkError(cli.Post(samples, eng, "", octet), 400, "InvalidArgument", "bad_image", "empty");
    checkError(cli.Post(samples, eng, pgm(4, 3, "\x01"), octet), 400, "InvalidArgument",
               "bad_image", "truncated");
    res = cli.Post(samples, eng, "P5 20000 20000 255\n", octet);
    checkError(res, 400, "InvalidArgument", "image_too_large", "over 256 MiB decoded");
    CHECK(parseBody(res)["error"]["message"] ==
          "the PGM image is 20000x20000 and would take 382 MiB decoded, more than 256 MiB");
    checkError(cli.Post(samples + "?name=" + std::string(256, 'a'), eng, gray_pgm, octet), 400,
               "InvalidArgument", "", "long name");
    checkError(cli.Post(samples + "?name=%FF", eng, gray_pgm, octet), 400, "InvalidArgument", "",
               "bad UTF-8 name");
    // PNG：带 OpenCV 时认，不带时这个版本不认。
#if defined(OI_TEST_WITH_OPENCV)
    std::vector<unsigned char> png;
    CHECK(cv::imencode(".png", cv::Mat(2, 3, CV_16UC1, cv::Scalar(1234)), png));
    res = cli.Post(samples, eng, std::string(png.begin(), png.end()), octet);
    j = parseBody(res);
    CHECK(res && res->status == 200 && j["sample"]["id"] == 3);
    CHECK(j["sample"]["width"] == 3 && j["sample"]["depth"] == "u16");
    res = cli.Delete(samples + "/3", eng);
    CHECK(res && res->status == 204);
#else
    const std::string png_header(
        "\x89PNG\r\n\x1a\n\0\0\0\x0dIHDR\0\0\0\x03\0\0\0\x02\x10\0\0\0\0"
        "\0\0\0\0",
        33);
    res = cli.Post(samples, eng, png_header, octet);
    checkError(res, 400, "InvalidArgument", "bad_image", "PNG without OpenCV");
    CHECK(parseBody(res)["error"]["message"] ==
          "this build reads only PGM and PPM images; PNG needs a build with OpenCV");
#endif
    // 失败的上传不占编号（这里有过 OpenCV 的 3 号）。
    const std::uint64_t next_id = uploadedId(cli.Post(samples, eng, gray_pgm, octet));
#if defined(OI_TEST_WITH_OPENCV)
    CHECK(next_id == 4);
#else
    CHECK(next_id == 3);
#endif
    res = cli.Delete(samples + "/" + std::to_string(next_id), eng);
    CHECK(res && res->status == 204);

    // 列出：从新到旧，本机不登录也能看。
    j = parseBody(cli.Get(samples));
    CHECK(j["samples"].size() == 2 && j["samples"][0]["id"] == 2 && j["samples"][1] == first);

    // 整张缩小图：头里是 sample，没有 station、seq、frame_id。
    ImageMessage m = parseImageMessage(cli.Get(samples + "/1/image?max_side=16"));
    CHECK(m.ok && m.header == Json({{"type", "image"},
                                    {"sample", 1},
                                    {"x", 0},
                                    {"y", 0},
                                    {"width", 4},
                                    {"height", 3},
                                    {"channels", 1},
                                    {"depth", "u8"},
                                    {"source_width", 4},
                                    {"source_height", 3}}));
    CHECK(m.ok && pixel(m, 3, 2) == 50);
    // 原图局部：不缩小、不换位深，超出的裁掉；B、G、R 的顺序。
    m = parseImageMessage(cli.Get(samples + "/2/region?x=1&y=0&w=5&h=5"));
    CHECK(m.ok && m.header == Json({{"type", "region"},
                                    {"sample", 2},
                                    {"x", 1},
                                    {"y", 0},
                                    {"width", 1},
                                    {"height", 1},
                                    {"channels", 3},
                                    {"depth", "u16"},
                                    {"source_width", 2},
                                    {"source_height", 1}}));
    CHECK(m.ok && pixel16(m, 0, 0, 0) == 65535 && pixel16(m, 0, 0, 2) == 4000);
    checkError(cli.Get(samples + "/2/region?x=5&y=0&w=2&h=2"), 400, "InvalidArgument",
               "out_of_image", "outside");
    checkError(cli.Get(samples + "/2/image?max_side=8"), 400, "InvalidArgument", "", "max_side");
    // 样图不在、编号不对。
    checkError(cli.Get(samples + "/99/image"), 404, "NotFound", "sample_not_found",
               "missing image");
    checkError(cli.Get(samples + "/99/region?x=0&y=0&w=1&h=1"), 404, "NotFound", "sample_not_found",
               "missing region");
    checkError(cli.Get(samples + "/0/image"), 400, "InvalidArgument", "", "sample 0");
    checkError(cli.Get(samples + "/x1/image"), 400, "InvalidArgument", "", "sample x1");

    // 删除：204，本来就不在也是 204；viewer 不能删。
    checkError(cli.Delete(samples + "/1", bearer(wang)), 403, "PermissionDenied", "",
               "viewer delete");
    for (int i = 0; i < 2; ++i) {
        res = cli.Delete(samples + "/1", eng);
        CHECK(res && res->status == 204 && res->body.empty());
    }
    j = parseBody(cli.Get(samples));
    CHECK(j["samples"].size() == 1 && j["samples"][0]["id"] == 2);
    checkError(cli.Get(samples + "/1/image"), 404, "NotFound", "sample_not_found", "deleted");
    checkError(cli.Delete(samples + "/one", eng), 400, "InvalidArgument", "", "delete one");

    // 最多 16 张：再传 16 张，最早的（2 号）被丢掉。
    std::uint64_t last = 0;
    for (int i = 0; i < 16; ++i) {
        last = uploadedId(cli.Post(samples, eng, gray_pgm, octet));
    }
    j = parseBody(cli.Get(samples));
    CHECK(j["samples"].size() == 16 && j["samples"][0]["id"] == last &&
          j["samples"][15]["id"] == last - 15);
    checkError(cli.Get(samples + "/2/image"), 404, "NotFound", "sample_not_found", "dropped");

    // 正文要带 Content-Length：分块传输的不收（JSON 的也一样）。
    const auto chunked = [](const std::string& body) {
        return [body](std::size_t, httplib::DataSink& sink) {
            sink.write(body.data(), body.size());
            sink.done();
            return true;
        };
    };
    checkError(cli.Post(samples, eng, chunked(gray_pgm), octet), 411, "InvalidArgument", "",
               "chunked sample");
    checkError(cli.Post("/api/v1/auth/login", chunked("{}"), "application/json"), 411,
               "InvalidArgument", "", "chunked json");
    // 上限按资源：样图 64 MiB，别的 8 MiB。客户端先发头（Expect: 100-continue），服务不收正文
    // 就返回 413。
    const auto never_sent = [](std::size_t, std::size_t, httplib::DataSink&) { return false; };
    checkError(cli.Post(samples, eng, std::size_t{64} * 1024 * 1024 + 1, never_sent, octet), 413,
               "InvalidArgument", "", "sample over 64 MiB");
    checkError(cli.Post("/api/v1/run/start", eng, std::size_t{8} * 1024 * 1024 + 1, never_sent,
                        "application/json"),
               413, "InvalidArgument", "", "json over 8 MiB");

    // 上传、删除不写审计日志。
    CHECK(readAuditFile(data_dir / "audit.jsonl").size() == audit_lines);
    server.stop();
}

}  // namespace

int main() {
    testStore();
    testServer();
    if (g_failures.load() == 0) std::cout << "all oi_station sample tests passed\n";
    return g_failures.load();
}
