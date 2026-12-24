// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 字模库（docs/api/service-api.md 3.28）的测试。退出码 = 失败的检查数。
// 1. FontLibrary：直接拷进来的、有问题的、不是字模文件的。
// 2. 起服务调接口：新建 → 列出 → 读 → 改（版本号）→ 被流程用着时不能删 → 删除；备份、角色、审计
//    日志、fonts_changed。
#include <httplib.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "config_files.h"
#include "font_library.h"
#include "run_test_support.h"
#include "station_server.h"

namespace {

using namespace station_test;
using oi::station::ConfigText;
using oi::station::contentRevision;
using oi::station::FontInfo;
using oi::station::FontLibrary;

Json glyph(const std::string& c) {
    Json rows = Json::array();
    for (int i = 0; i < 28; ++i) rows.push_back("00000000ffff00000000");
    return {{"char", c}, {"pixels", rows}, {"aspect", 0.3}, {"top", 0.0}, {"bottom", 1.0}};
}

Json fontContent(const std::vector<std::string>& chars) {
    Json glyphs = Json::array();
    for (const std::string& c : chars) glyphs.push_back(glyph(c));
    return {{"format", "openinspect.ocr_font"}, {"version", 1}, {"glyphs", glyphs}};
}

std::vector<std::string> filesIn(const fs::path& dir) {
    std::error_code ec;
    std::vector<std::string> names;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        names.push_back(it->path().filename().u8string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

void testLibrary() {
    TempDir dir;
    const fs::path root = dir.path / "fonts";
    const FontLibrary library(root.u8string());
    CHECK(library.list().empty());  // 目录还没建

    const std::string text = fontContent({"B", "字", "A", "B"}).dump();
    fs::create_directories(root / "folder.json");
    writeFile(root / fs::u8path("喷码机.json"), text);
    writeFile(root / "broken.json", "{");
    writeFile(root / "notes.txt", text);
    writeFile(root / ".hidden.json", text);
    writeFile(root / "half.json.tmp-7", text);
    fs::last_write_time(root / "broken.json",
                        fs::file_time_type::clock::now() - std::chrono::hours(1));
    const std::vector<FontInfo> fonts = library.list();
    CHECK(fonts.size() == 2);
    if (fonts.size() != 2) return;
    const FontInfo& good = fonts[0];  // 新的在前
    CHECK(good.name == "喷码机" && good.problem.empty() && good.glyphs == 4);
    CHECK(good.chars == (std::vector<std::string>{"A", "B", "字"}));
    CHECK(good.size_bytes == text.size() && good.revision == contentRevision(text));
    CHECK(good.path == oi::station::displayPath((root / fs::u8path("喷码机.json")).u8string()));
    const auto age = std::chrono::system_clock::now() - good.time;
    CHECK(age > std::chrono::seconds(-5) && age < std::chrono::minutes(5));
    CHECK(fonts[1].name == "broken" && fonts[1].glyphs == 0 && fonts[1].chars.empty());
    CHECK(fonts[1].problem.find("not a JSON object") != std::string::npos);

    FontInfo f;
    ConfigText file;
    CHECK(library.find("喷码机", &f, &file) && file.bytes == text);
    for (const char* name : {"folder", "notes", "notes.txt", ".hidden", "half", "喷码机.json", "..",
                             "", "../fonts/x"}) {
        CHECK(!library.find(name, &f));
    }
    CHECK(library.taken("BROKEN") && library.taken("folder") && !library.taken("half"));
}

std::string quoted(const std::string& revision) { return "\"" + revision + "\""; }

void testServer() {
    TempDir dir;
    const fs::path flows = dir.path / "flows";
    fs::create_directories(flows);
    const auto flowText = [](const std::string& font_path) {
        Json node = {{"id", "read"}, {"op", "read.ocr_font"}, {"params", Json::object()}};
        node["params"]["font_path"] = font_path;
        return Json({{"format", "openinspect.flow"}, {"nodes", Json::array({node})}}).dump();
    };
    writeFile(flows / "top.json", flowText("../fonts/喷码机.json"));
    Json top = station("top", "cam_a");
    top["flow"] = "flows/top.json";
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path, {top});
    writeUsersFile(dir.path / "users.json");
    const fs::path data_dir = dir.path / "data";
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = data_dir.u8string();
    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client cli("127.0.0.1", server.port());
    const httplib::Headers eng = bearer(loginToken(cli, "zhang"));
    const httplib::Headers viewer = bearer(loginToken(cli, "wang"));
    const std::string fonts = "/api/v1/fonts";
    const std::string printer = fonts + "/%E5%96%B7%E7%A0%81%E6%9C%BA";

    auto ws = connectEvents(server.port());
    CHECK(ws->connect() && ws->send(std::string("{\"type\":\"hello\"}")));
    CHECK(!nextMessageOfType(*ws, "welcome").is_null());

    const auto put = [&](httplib::Headers headers, const std::string& path, const Json& content,
                         const std::string& condition, const std::string& value) {
        if (!condition.empty()) headers.emplace(condition, value);
        return cli.Put(path, headers, Json({{"content", content}}).dump(), "application/json");
    };
    const auto create = [&](const std::string& path, const Json& content) {
        return put(eng, path, content, "If-None-Match", "*");
    };
    CHECK(parseBody(cli.Get(fonts)) == Json({{"fonts", Json::array()}}));

    // 新建。
    checkError(put(viewer, printer, fontContent({"A"}), "If-None-Match", "*"), 403,
               "PermissionDenied", "", "viewer save");
    checkError(put(eng, printer, fontContent({"A"}), "", ""), 428, "FailedPrecondition",
               "revision_required", "no condition");
    checkError(put(eng, printer, fontContent({"A"}), "If-Match", quoted("0")), 404, "NotFound",
               "font_not_found", "replace nothing");
    checkError(create(fonts + "/a%3Ab", fontContent({"A"})), 400, "InvalidArgument", "bad_name",
               "bad name");
    checkError(create(fonts + "/..%5Cx", fontContent({"A"})), 400, "InvalidArgument", "bad_name",
               "path in the name");
    auto res = create(printer, fontContent({"A", "BB"}));
    checkError(res, 400, "InvalidArgument", "bad_font", "bad glyph");
    CHECK(parseBody(res)["error"]["message"].get<std::string>().find("glyphs[1]") !=
          std::string::npos);
    checkError(cli.Put(printer, eng, "{}", "application/json"), 428, "FailedPrecondition",
               "revision_required", "no content");
    CHECK(!fs::exists(dir.path / "fonts"));
    Json content = fontContent({"B", "A", "B"});
    content["name"] = "别的名字";
    res = create(printer, content);
    CHECK(res && res->status == 200);
    Json body = parseBody(res);
    const Json font = body["font"];
    CHECK(body["backup"].is_null());
    CHECK(font["name"] == "喷码机" && font["glyphs"] == 3 && font["chars"] == Json({"A", "B"}) &&
          font["problem"].is_null() && font["used_by"] == Json({"top"}));
    const std::string first = font["revision"].get<std::string>();
    CHECK(res->get_header_value("ETag") == quoted(first));
    const fs::path file = dir.path / "fonts" / fs::u8path("喷码机.json");
    CHECK(contentRevision(fileText(file)) == first);
    CHECK(Json::parse(fileText(file))["name"] == "喷码机");  // 名字由服务写
    Json j = nextMessageOfType(*ws, "fonts_changed");
    CHECK(j["font"] == "喷码机" && j["change"] == "saved" && j["by"] == "zhang" &&
          j["time"].is_string());

    // 列出、读，本机不登录也能看。
    CHECK(parseBody(cli.Get(fonts))["fonts"] == Json::array({font}));
    res = cli.Get(printer);
    CHECK(res && res->get_header_value("ETag") == quoted(first));
    body = parseBody(res);
    CHECK(body["font"] == font && body["content"]["glyphs"].size() == 3);
    checkError(cli.Get(fonts + "/nope"), 404, "NotFound", "font_not_found", "no font");
    checkError(cli.Get(fonts + "/a%3Ab"), 400, "InvalidArgument", "bad_name", "read bad name");

    // 改：版本号对不上不行，旧的有备份。
    checkError(create(printer, content), 412, "FailedPrecondition", "file_exists", "create again");
    checkError(put(eng, printer, content, "If-Match", quoted("0")), 412, "FailedPrecondition",
               "revision_mismatch", "old revision");
    const std::string before = fileText(file);
    res = put(eng, printer, fontContent({"C"}), "If-Match", quoted(first));
    CHECK(res && res->status == 200);
    body = parseBody(res);
    CHECK(body["font"]["chars"] == Json({"C"}) && body["font"]["revision"] != first);
    CHECK(fileText(data_dir / fs::u8path(body["backup"].get<std::string>())) == before);
    CHECK(filesIn(dir.path / "fonts").size() == 1);  // 没留下临时文件
    // 只差大小写的也算同名。
    CHECK(create(fonts + "/Laser", fontContent({})) != nullptr);
    checkError(create(fonts + "/LASER", fontContent({})), 412, "FailedPrecondition", "file_exists",
               "case");
    checkError(put(eng, fonts + "/LASER", fontContent({}), "If-Match", quoted("0")), 404,
               "NotFound", "font_not_found", "replace with another case");

    // 有问题的也列出来，能看、能换掉。
    writeFile(dir.path / "fonts" / "broken.json", "{\"format\":\"openinspect.flow\"}");
    body = parseBody(cli.Get(fonts + "/broken"));
    CHECK(body["content"].is_null() && body["font"]["problem"]["code"] == "bad_font" &&
          body["font"]["glyphs"] == 0);
    res = put(eng, fonts + "/broken", fontContent({"1"}), "If-Match",
              quoted(body["font"]["revision"].get<std::string>()));
    CHECK(res && res->status == 200);

    // 流程在用，不能删；流程换掉以后能删，也有备份。
    checkError(cli.Delete(printer, viewer), 403, "PermissionDenied", "", "viewer delete");
    res = cli.Delete(printer, eng);
    checkError(res, 409, "FailedPrecondition", "font_in_use", "in use");
    CHECK(parseBody(res)["used_by"] == Json({"top"}));
    writeFile(flows / "top.json", flowText("../fonts/Laser.json"));
    const std::size_t backups = filesIn(data_dir / "backups").size();
    for (int i = 0; i < 2; ++i) {
        res = cli.Delete(printer, eng);
        CHECK(res && res->status == 204);
    }
    CHECK(!fs::exists(file) && filesIn(data_dir / "backups").size() == backups + 1);
    checkError(cli.Delete(fonts + "/a%3Ab", eng), 400, "InvalidArgument", "bad_name",
               "delete bad name");
    do {
        j = nextMessageOfType(*ws, "fonts_changed");
    } while (!j.is_null() && j["change"] != "deleted");
    CHECK(!j.is_null() && j["font"] == "喷码机");

    // 审计日志：失败的也记。
    std::vector<std::string> audit;
    for (const auto& e : readAuditFile(data_dir / "audit.jsonl")) {
        const std::string action = e["action"].get<std::string>();
        if (action.compare(0, 5, "font.") != 0 || e["target"] != "喷码机") continue;
        audit.push_back(action + " " + e["result"].get<std::string>());
        if (e["result"] != "ok" || !e["detail"].contains("old_revision")) continue;
        CHECK(e["detail"]["backup"].is_string() && e["detail"]["glyphs"] == 1);
    }
    CHECK(audit == (std::vector<std::string>{
                       "font.save FailedPrecondition", "font.save NotFound",
                       "font.save InvalidArgument", "font.save FailedPrecondition", "font.save ok",
                       "font.save FailedPrecondition", "font.save FailedPrecondition",
                       "font.save ok", "font.delete FailedPrecondition", "font.delete ok"}));
    ws->close();
    server.stop();
}

}  // namespace

int main() {
    testLibrary();
    testServer();
    if (g_failures.load() == 0) std::cout << "all oi_station font tests passed\n";
    return g_failures.load();
}
