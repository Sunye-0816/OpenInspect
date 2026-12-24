// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 工位文件（oi/station.h）的测试。退出码 = 失败的检查数。
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>

#include "oi/station.h"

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

// 解析失败时返回错误消息，成功时返回空字符串。失败的返回码必须是 kInvalidArgument。
std::string parseError(const std::string& text) {
    oi::StationFile file;
    const oi::Status st = oi::parseStationFile(text, "", &file);
    if (st.ok()) return "";
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    return st.message();
}

// 期望解析失败，并且错误消息里有 expected。
void expectError(const std::string& text, const std::string& expected, int line) {
    const std::string message = parseError(text);
    if (message.empty() || !contains(message, expected)) {
        ++g_failures;
        std::cerr << __FILE__ << ":" << line << ": expected error containing '" << expected
                  << "', got '" << message << "'\n";
    }
}
#define EXPECT_ERROR(text, expected) expectError((text), (expected), __LINE__)

const char* kHead = R"({"format": "openinspect.station", "version": 1, "stations": [)";

// 用工位对象（JSON 文本）拼出完整的工位文件。
std::string withStations(const std::string& stations) { return kHead + stations + "]}"; }

// 用一个相机对象拼出只有一个工位的工位文件；extra 是工位对象里额外的键（以逗号开头）。
std::string withCamera(const std::string& camera, const std::string& extra = "") {
    return withStations(R"({"id": "top", "flow": "top.json", "cameras": [)" + camera + "]" + extra +
                        "}");
}

const char* kCamera = R"({"driver": "acquire.aravis", "id": "192.168.1.20"})";

// 用工位的额外键拼出工位文件（相机用 kCamera）。
std::string withStationKeys(const std::string& extra) { return withCamera(kCamera, extra); }

bool samePath(const std::string& actual, const fs::path& expected) {
    return fs::u8path(actual).lexically_normal() == expected.lexically_normal();
}

void testMinimalDefaults() {
    oi::StationFile file;
    const oi::Status st = oi::parseStationFile(withStationKeys(""), "", &file);
    CHECK(st.ok());
    if (!st.ok()) {
        std::cerr << st.message() << "\n";
        return;
    }
    CHECK(file.name.empty());
    CHECK(file.stations.size() == 1);
    if (file.stations.size() != 1) return;
    const oi::StationConfig& s = file.stations[0];
    CHECK(s.id == "top");
    CHECK(s.flow_path == "top.json");  // base_dir 为空时保持原样
    CHECK(s.grab_timeout_ms == 1000);
    CHECK(s.reconnect_interval_ms == 2000);
    CHECK(s.pair_window_ms == 50);
    CHECK(s.save_when == oi::SaveImagesWhen::kNever);
    CHECK(s.save_dir.empty());
    CHECK(s.save_max_files == 1000);
    CHECK(s.save_ok_every == 0);
    // 没写 records 时按任务 026 的默认值：记录 90 天，图 30 天、总共 20 GiB。
    CHECK(file.records.keep_days == 90);
    CHECK(file.records.image_keep_days == 30);
    CHECK(file.records.image_max_gb == 20);
    CHECK(s.cameras.size() == 1);
    if (s.cameras.size() != 1) return;
    const oi::StationCamera& c = s.cameras[0];
    CHECK(c.input == "image");
    CHECK(c.driver == "acquire.aravis");
    CHECK(c.open.id == "192.168.1.20");
    CHECK(c.open.buffer_count == 0);
    CHECK(c.open.options.empty());
    CHECK(c.features.empty());
    CHECK(c.trigger == oi::CameraTrigger::kCamera);
    CHECK(c.software_trigger_interval_ms == 0);
}

void testFullFile() {
    const fs::path base = fs::temp_directory_path() / "oi_station_base" / "sub";
    const std::string abs_flow = (fs::temp_directory_path() / "side.json").generic_u8string();
    const std::string abs_dir = (fs::temp_directory_path() / "side_images").generic_u8string();
    const std::string text =
        u8R"({
  "format": "openinspect.station",
  "version": 1,
  "name": "一号线",
  "description": "顶面和侧面",
  "ui": {"anything": [1, 2, 3]},
  "records": {"keep_days": 365, "image_keep_days": 0, "image_max_gb": 100},
  "stations": [
    {
      "id": "top",
      "description": "顶面",
      "ui": {"x": 1},
      "flow": "flows/top.json",
      "cameras": [
        {
          "input": "top_image",
          "description": "顶面相机",
          "driver": "acquire.aravis",
          "id": "192.168.1.20",
          "buffer_count": 16,
          "options": {"aravis.packet_resend": "false"},
          "features": [
            {"name": "TriggerSelector", "value": "FrameStart"},
            {"name": "TriggerMode", "value": "On"},
            {"name": "TriggerSource", "value": "Line0"},
            {"name": "ExposureTime", "value": "5000"},
            {"name": "DeviceUserID", "value": ""}
          ],
          "trigger": "command",
          "software_trigger_interval_ms": 0
        }
      ],
      "grab_timeout_ms": 500,
      "reconnect_interval_ms": 5000,
      "save_images": {"when": "ng", "dir": "图片/顶面", "max_files": 0, "ok_every": 100}
    },
    {
      "id": "side_2",
      "flow": ")" +
        abs_flow +
        u8R"(",
      "cameras": [{"driver": "acquire.aravis", "id": "Fake_1", "trigger": "camera", "software_trigger_interval_ms": 200}],
      "save_images": {"when": "all", "dir": ")" +
        abs_dir +
        u8R"("}
    },
    {
      "id": "third",
      "flow": "../shared/third.json",
      "cameras": [{"driver": "acquire.other", "id": "192.168.1.20"}],
      "save_images": {"when": "never"}
    }
  ]
})";
    oi::StationFile file;
    const oi::Status st = oi::parseStationFile(text, base.u8string(), &file);
    CHECK(st.ok());
    if (!st.ok()) {
        std::cerr << st.message() << "\n";
        return;
    }
    CHECK(file.name == u8"一号线");
    CHECK(file.records.keep_days == 365);
    CHECK(file.records.image_keep_days == 0);
    CHECK(file.records.image_max_gb == 100);
    CHECK(file.stations.size() == 3);
    if (file.stations.size() != 3) return;

    const oi::StationConfig& top = file.stations[0];
    CHECK(top.id == "top");
    CHECK(samePath(top.flow_path, base / "flows" / "top.json"));
    CHECK(fs::u8path(top.flow_path).is_absolute());
    CHECK(top.grab_timeout_ms == 500);
    CHECK(top.reconnect_interval_ms == 5000);
    CHECK(top.save_when == oi::SaveImagesWhen::kNg);
    CHECK(samePath(top.save_dir, base / fs::u8path(u8"图片") / fs::u8path(u8"顶面")));
    CHECK(top.save_max_files == 0);
    CHECK(top.save_ok_every == 100);
    CHECK(top.cameras.size() == 1);
    if (top.cameras.size() == 1) {
        const oi::StationCamera& c = top.cameras[0];
        CHECK(c.input == "top_image");
        CHECK(c.open.buffer_count == 16);
        CHECK(c.open.options.size() == 1);
        CHECK(c.open.options.count("aravis.packet_resend") == 1 &&
              c.open.options.at("aravis.packet_resend") == "false");
        // 参数保持文件里的顺序，空字符串的值也可以。
        CHECK(c.features.size() == 5);
        if (c.features.size() == 5) {
            CHECK(c.features[0].name == "TriggerSelector" && c.features[0].value == "FrameStart");
            CHECK(c.features[1].name == "TriggerMode" && c.features[1].value == "On");
            CHECK(c.features[2].name == "TriggerSource" && c.features[2].value == "Line0");
            CHECK(c.features[3].name == "ExposureTime" && c.features[3].value == "5000");
            CHECK(c.features[4].name == "DeviceUserID" && c.features[4].value.empty());
        }
        CHECK(c.trigger == oi::CameraTrigger::kCommand);
    }

    const oi::StationConfig& side = file.stations[1];
    CHECK(side.id == "side_2");
    CHECK(side.flow_path == abs_flow);  // 绝对路径原样保留
    CHECK(side.save_when == oi::SaveImagesWhen::kAll);
    CHECK(side.save_dir == abs_dir);
    CHECK(side.save_max_files == 1000);
    CHECK(side.save_ok_every == 0);
    CHECK(side.cameras.size() == 1 && side.cameras[0].software_trigger_interval_ms == 200);
    CHECK(side.cameras.size() == 1 && side.cameras[0].trigger == oi::CameraTrigger::kCamera);

    // 不同驱动下相同的 ID 不算同一台相机。
    const oi::StationConfig& third = file.stations[2];
    CHECK(samePath(third.flow_path, base.parent_path() / "shared" / "third.json"));
    CHECK(third.save_when == oi::SaveImagesWhen::kNever);
    CHECK(third.save_dir.empty());
    CHECK(third.cameras.size() == 1 && third.cameras[0].driver == "acquire.other");
}

void testBomAndUnchangedOnFailure() {
    oi::StationFile file;
    CHECK(oi::parseStationFile("\xEF\xBB\xBF" + withStationKeys(""), "", &file).ok());

    oi::StationFile kept;
    kept.name = "keep";
    CHECK(!oi::parseStationFile(withStationKeys(R"(, "grab_timeout_ms": 0)"), "", &kept).ok());
    CHECK(kept.name == "keep");
    CHECK(kept.stations.empty());
    CHECK(oi::parseStationFile("{}", "", nullptr).code() == oi::StatusCode::kInvalidArgument);
}

void testTopLevelErrors() {
    EXPECT_ERROR(R"({"format": })", "line 1");
    EXPECT_ERROR("[]", "must be a JSON object");
    EXPECT_ERROR(R"({"version": 1, "stations": []})", "\"format\" must be \"openinspect.station\"");
    EXPECT_ERROR(R"({"format": "openinspect.flow", "version": 1, "stations": []})",
                 "\"format\" must be \"openinspect.station\"");
    EXPECT_ERROR(R"({"format": "openinspect.station", "stations": []})",
                 "\"version\" must be an integer");
    EXPECT_ERROR(R"({"format": "openinspect.station", "version": "1", "stations": []})",
                 "\"version\" must be an integer");
    EXPECT_ERROR(R"({"format": "openinspect.station", "version": 0, "stations": []})",
                 "unsupported station file version 0 (this build reads 1 to 2)");
    EXPECT_ERROR(R"({"format": "openinspect.station", "version": 3, "stations": []})",
                 "unsupported station file version 3 (this build reads 1 to 2)");
    EXPECT_ERROR(R"({"format": "openinspect.station", "version": 1, "station": []})",
                 "unknown key \"station\" in the station file");
    EXPECT_ERROR(R"({"format": "openinspect.station", "version": 1})", "missing \"stations\"");
    EXPECT_ERROR(R"({"format": "openinspect.station", "version": 1, "stations": []})",
                 "\"stations\" must be a non-empty array");
    EXPECT_ERROR(R"({"format": "openinspect.station", "version": 1, "stations": {}})",
                 "\"stations\" must be a non-empty array");
    EXPECT_ERROR(R"({"format": "openinspect.station", "version": 1, "name": 3, "stations": []})",
                 "\"name\" must be a string");
}

void testStationErrors() {
    EXPECT_ERROR(withStations("1"), "each station must be an object");
    EXPECT_ERROR(withStationKeys(R"(, "camera": {})"), "unknown key \"camera\" in a station");
    EXPECT_ERROR(withStations(R"({"flow": "a.json", "cameras": []})"), "missing \"id\"");
    EXPECT_ERROR(withStations(R"({"id": "1top", "flow": "a.json", "cameras": []})"),
                 "station \"id\" must use letters");
    EXPECT_ERROR(withStations(R"({"id": "top-1", "flow": "a.json", "cameras": []})"),
                 "station \"id\" must use letters");
    EXPECT_ERROR(withStations(R"({"id": "top", "cameras": []})"),
                 "station \"top\" is missing \"flow\"");
    EXPECT_ERROR(withStations(R"({"id": "top", "flow": "", "cameras": []})"),
                 "\"flow\" must be a non-empty string");
    EXPECT_ERROR(withStations(R"({"id": "top", "flow": "a.json"})"),
                 "station \"top\" is missing \"cameras\"");
    EXPECT_ERROR(withStations(R"({"id": "top", "flow": "a.json", "cameras": {}})"),
                 "\"cameras\" must be an array");
    EXPECT_ERROR(withStations(R"({"id": "top", "flow": "a.json", "cameras": []})"),
                 "must have at least one camera");
    EXPECT_ERROR(withCamera(std::string(kCamera) + R"(, {"driver": "acquire.aravis", "id": "b"})"),
                 "has 2 cameras; several cameras in one station need \"version\": 2");
    EXPECT_ERROR(withStationKeys(R"(, "grab_timeout_ms": 9)"), "[10, 60000]");
    EXPECT_ERROR(withStationKeys(R"(, "grab_timeout_ms": 60001)"), "[10, 60000]");
    EXPECT_ERROR(withStationKeys(R"(, "grab_timeout_ms": 100.5)"), "[10, 60000]");
    EXPECT_ERROR(withStationKeys(R"(, "reconnect_interval_ms": 99)"), "[100, 600000]");

    // 重复的工位 ID：错误指向第二个工位的 id（第 3 行）。
    const std::string dup =
        std::string(kHead) + "\n" +
        R"({"id": "top", "flow": "a.json", "cameras": [{"driver": "acquire.aravis", "id": "a"}]},)" +
        "\n" +
        R"({"id": "top", "flow": "b.json", "cameras": [{"driver": "acquire.aravis", "id": "b"}]}]})";
    const std::string message = parseError(dup);
    CHECK(contains(message, "duplicate station id \"top\""));
    CHECK(contains(message, "line 3"));

    // 同一台相机（驱动名和 ID 都相同）写在两个工位里。
    EXPECT_ERROR(
        withStations(
            R"({"id": "a", "flow": "a.json", "cameras": [{"driver": "acquire.aravis", "id": "cam"}]},
               {"id": "b", "flow": "b.json", "cameras": [{"driver": "acquire.aravis", "id": "cam"}]})"),
        "camera \"cam\" (driver \"acquire.aravis\") is used by both station \"a\" and station "
        "\"b\"");
}

void testCameraErrors() {
    EXPECT_ERROR(withCamera("\"cam\""), "each camera must be an object");
    EXPECT_ERROR(withCamera(R"({"driver": "acquire.aravis", "id": "a", "ip": "1.2.3.4"})"),
                 "unknown key \"ip\" in a camera");
    EXPECT_ERROR(withCamera(R"({"id": "a"})"), "camera is missing \"driver\"");
    EXPECT_ERROR(withCamera(R"({"driver": "aravis", "id": "a"})"), "camera driver name");
    EXPECT_ERROR(withCamera(R"({"driver": "acquire.aravis"})"), "camera is missing \"id\"");
    EXPECT_ERROR(withCamera(R"({"driver": "acquire.aravis", "id": ""})"),
                 "\"id\" must be a non-empty string");
    EXPECT_ERROR(withCamera(R"({"driver": "acquire.aravis", "id": "a", "input": "1image"})"),
                 "flow input name");
    EXPECT_ERROR(withCamera(R"({"driver": "acquire.aravis", "id": "a", "input": "input.image"})"),
                 "flow input name");
    EXPECT_ERROR(withCamera(R"({"driver": "acquire.aravis", "id": "a", "buffer_count": -1})"),
                 "[0, 1024]");
    EXPECT_ERROR(withCamera(R"({"driver": "acquire.aravis", "id": "a", "buffer_count": 1025})"),
                 "[0, 1024]");
    EXPECT_ERROR(withCamera(R"({"driver": "acquire.aravis", "id": "a", "buffer_count": "8"})"),
                 "[0, 1024]");
    EXPECT_ERROR(withCamera(R"({"driver": "acquire.aravis", "id": "a", "options": []})"),
                 "\"options\" must be an object");
    EXPECT_ERROR(
        withCamera(R"({"driver": "acquire.aravis", "id": "a", "options": {"aravis.x": 1}})"),
        "option \"aravis.x\" must be a string");
    EXPECT_ERROR(
        withCamera(
            R"({"driver": "acquire.aravis", "id": "a", "software_trigger_interval_ms": -1})"),
        "[0, 3600000]");
    EXPECT_ERROR(withCamera(R"({"driver": "acquire.aravis", "id": "a", "trigger": "software"})"),
                 "\"trigger\" must be \"camera\" or \"command\"");
    EXPECT_ERROR(withCamera(R"({"driver": "acquire.aravis", "id": "a", "trigger": true})"),
                 "\"trigger\" must be \"camera\" or \"command\"");
    // 等信号拍照时不能再定时触发。
    EXPECT_ERROR(withCamera(R"({"driver": "acquire.aravis", "id": "a", "trigger": "command",
                                "software_trigger_interval_ms": 200})"),
                 "cannot be used with \"trigger\": \"command\"");
}

void testFeatureErrors() {
    auto withFeatures = [](const std::string& features) {
        return withCamera(R"({"driver": "acquire.aravis", "id": "a", "features": )" + features +
                          "}");
    };
    EXPECT_ERROR(withFeatures(R"({"ExposureTime": "5000"})"), "\"features\" must be an array");
    EXPECT_ERROR(withFeatures(R"(["ExposureTime"])"), "each feature must be an object");
    EXPECT_ERROR(withFeatures(R"([{"name": "ExposureTime", "val": "5000"}])"),
                 "unknown key \"val\" in a feature");
    EXPECT_ERROR(withFeatures(R"([{"value": "5000"}])"), "feature is missing \"name\"");
    EXPECT_ERROR(withFeatures(R"([{"name": "", "value": "5000"}])"),
                 "\"name\" must be a non-empty string");
    EXPECT_ERROR(withFeatures(R"([{"name": "ExposureTime"}])"),
                 "feature \"ExposureTime\" is missing \"value\"");
    EXPECT_ERROR(withFeatures(R"([{"name": "ExposureTime", "value": 5000}])"),
                 "feature \"ExposureTime\" value must be a string");
    EXPECT_ERROR(withFeatures(R"([{"name": "ReverseX", "value": true}])"),
                 "feature \"ReverseX\" value must be a string");
}

void testSaveImagesErrors() {
    EXPECT_ERROR(withStationKeys(R"(, "save_images": "ng")"), "\"save_images\" must be an object");
    EXPECT_ERROR(withStationKeys(R"(, "save_images": {"when": "ng", "dir": "x", "max": 1})"),
                 "unknown key \"max\"");
    EXPECT_ERROR(withStationKeys(R"(, "save_images": {"dir": "x"})"), "missing \"when\"");
    EXPECT_ERROR(withStationKeys(R"(, "save_images": {"when": "fail", "dir": "x"})"),
                 "\"when\" must be \"never\", \"ng\" or \"all\"");
    EXPECT_ERROR(withStationKeys(R"(, "save_images": {"when": "ng"})"), "missing \"dir\"");
    EXPECT_ERROR(withStationKeys(R"(, "save_images": {"when": "all", "dir": ""})"),
                 "\"dir\" must be a non-empty string");
    EXPECT_ERROR(withStationKeys(R"(, "save_images": {"when": "ng", "dir": "x", "max_files": -1})"),
                 "[0, 100000000]");

    // OK 件抽样只对 "ng" 有意义。
    EXPECT_ERROR(withStationKeys(R"(, "save_images": {"when": "ng", "dir": "x", "ok_every": -1})"),
                 "\"ok_every\" must be an integer in [0, 1000000]");
    EXPECT_ERROR(
        withStationKeys(R"(, "save_images": {"when": "ng", "dir": "x", "ok_every": 1000001})"),
        "[0, 1000000]");
    EXPECT_ERROR(
        withStationKeys(R"(, "save_images": {"when": "ng", "dir": "x", "ok_every": "100"})"),
        "[0, 1000000]");
    EXPECT_ERROR(withStationKeys(R"(, "save_images": {"when": "all", "dir": "x", "ok_every": 10})"),
                 "\"ok_every\" needs \"when\": \"ng\"");
    EXPECT_ERROR(withStationKeys(R"(, "save_images": {"when": "never", "ok_every": 10})"),
                 "\"ok_every\" needs \"when\": \"ng\"");
    // 写 0 和不写一样，哪种 when 都可以。
    CHECK(parseError(withStationKeys(
              R"(, "save_images": {"when": "all", "dir": "x", "ok_every": 0})")) == "");
    CHECK(parseError(withStationKeys(R"(, "save_images": {"when": "never", "ok_every": 0})")) ==
          "");
}

// 用几台相机（JSON 文本，逗号隔开）和工位的额外键拼出格式版本 2 的工位文件。
std::string withCameras(const std::string& cameras, const std::string& extra = "") {
    return R"({"format": "openinspect.station", "version": 2, "stations": [)"
           R"({"id": "box", "flow": "box.json", "cameras": [)" +
           cameras + "]" + extra + "}]}";
}

// 一台测试相机；extra 是相机对象里额外的键（以逗号开头）。
std::string patternCamera(const std::string& input, int number, const std::string& extra = "") {
    return R"({"input": ")" + input + R"(", "driver": "acquire.test_pattern", "id": "pattern-)" +
           std::to_string(number) + "\"" + extra + "}";
}

void testSeveralCameras() {
    oi::StationFile file;
    const std::string two = patternCamera("top", 1) + "," + patternCamera("side", 2);
    oi::Status st = oi::parseStationFile(withCameras(two), "", &file);
    CHECK(st.ok());
    CHECK(file.stations.size() == 1);
    if (st.ok() && file.stations.size() == 1) {
        const oi::StationConfig& s = file.stations[0];
        CHECK(s.cameras.size() == 2);
        CHECK(s.pair_window_ms == 50);
        if (s.cameras.size() == 2) {
            CHECK(s.cameras[0].input == "top" && s.cameras[0].open.id == "pattern-1");
            CHECK(s.cameras[1].input == "side" && s.cameras[1].open.id == "pattern-2");
        }
    }
    st = oi::parseStationFile(withCameras(two, R"(, "pair_window_ms": 20)"), "", &file);
    CHECK(st.ok() && file.stations.size() == 1 && file.stations[0].pair_window_ms == 20);

    // 版本 2 也能只有一台相机，和版本 1 一样。
    CHECK(parseError(withCameras(patternCamera("image", 1))).empty());

    // 最多 8 台。
    std::string many = patternCamera("c1", 1);
    for (int i = 2; i <= 8; ++i) many += "," + patternCamera("c" + std::to_string(i), i);
    CHECK(parseError(withCameras(many)).empty());
    EXPECT_ERROR(withCameras(many + "," + patternCamera("c9", 9)), "must have at most 8 cameras");

    // 都是等信号拍照，或者都按同样的间隔拍。
    const std::string command = R"(, "trigger": "command")";
    const std::string timed = R"(, "software_trigger_interval_ms": 200)";
    CHECK(parseError(withCameras(patternCamera("top", 1, command) + "," +
                                 patternCamera("side", 2, command)))
              .empty());
    CHECK(parseError(
              withCameras(patternCamera("top", 1, timed) + "," + patternCamera("side", 2, timed)))
              .empty());
    EXPECT_ERROR(withCameras(patternCamera("top", 1, command) + "," + patternCamera("side", 2)),
                 "station \"box\": all cameras of a station must have the same \"trigger\"");
    EXPECT_ERROR(withCameras(patternCamera("top", 1, timed) + "," + patternCamera("side", 2)),
                 "and \"software_trigger_interval_ms\"");

    // 每台相机各用一个流程输入；没写 input 就是 image。
    EXPECT_ERROR(withCameras(patternCamera("top", 1) + "," + patternCamera("top", 2)),
                 "station \"box\" has two cameras with \"input\": \"top\"");
    // 只差大小写也不行：存图的文件名在 Windows 上不分大小写。
    EXPECT_ERROR(withCameras(patternCamera("top", 1) + "," + patternCamera("Top", 2)),
                 "station \"box\" has two cameras with \"input\": \"Top\"");
    EXPECT_ERROR(withCameras(std::string(kCamera) + R"(, {"driver": "acquire.aravis", "id": "b"})"),
                 "two cameras with \"input\": \"image\"");
    EXPECT_ERROR(
        withCameras(patternCamera("top", 1) + "," + patternCamera("side", 1)),
        "camera \"pattern-1\" (driver \"acquire.test_pattern\") is listed twice in station "
        "\"box\"");

    EXPECT_ERROR(withCameras(two, R"(, "pair_window_ms": 0)"), "[1, 10000]");
    EXPECT_ERROR(withCameras(two, R"(, "pair_window_ms": 10001)"), "[1, 10000]");
    EXPECT_ERROR(withCameras(patternCamera("image", 1), R"(, "pair_window_ms": 50)"),
                 "\"pair_window_ms\" needs more than one camera");
    EXPECT_ERROR(withStationKeys(R"(, "pair_window_ms": 50)"),
                 "\"pair_window_ms\" needs more than one camera");
}

// 用顶层 records 的内容（JSON 文本）拼出工位文件。
std::string withRecords(const std::string& records) {
    return R"({"format": "openinspect.station", "version": 1, "records": )" + records +
           R"(, "stations": [{"id": "top", "flow": "top.json", "cameras": [)" + kCamera + "]}]}";
}

void testRecords() {
    // 只写一部分时，没写的用默认值。
    oi::StationFile file;
    oi::Status st = oi::parseStationFile(withRecords(R"({"image_max_gb": 5})"), "", &file);
    CHECK(st.ok());
    CHECK(file.records.keep_days == 90);
    CHECK(file.records.image_keep_days == 30);
    CHECK(file.records.image_max_gb == 5);

    // 空对象也可以；上限都能写到。
    st = oi::parseStationFile(withRecords("{}"), "", &file);
    CHECK(st.ok());
    CHECK(file.records.keep_days == 90 && file.records.image_keep_days == 30 &&
          file.records.image_max_gb == 20);
    st = oi::parseStationFile(
        withRecords(R"({"keep_days": 36500, "image_keep_days": 36500, "image_max_gb": 1000000})"),
        "", &file);
    CHECK(st.ok());
    CHECK(file.records.keep_days == 36500 && file.records.image_keep_days == 36500 &&
          file.records.image_max_gb == 1000000);

    EXPECT_ERROR(withRecords("[]"), "\"records\" must be an object");
    EXPECT_ERROR(withRecords(R"({"keep": 30})"), "unknown key \"keep\" in \"records\"");
    EXPECT_ERROR(withRecords(R"({"keep_days": -1})"),
                 "\"records\" \"keep_days\" must be an integer in [0, 36500]");
    EXPECT_ERROR(withRecords(R"({"keep_days": 36501})"), "[0, 36500]");
    EXPECT_ERROR(withRecords(R"({"image_keep_days": 1.5})"),
                 "\"image_keep_days\" must be an integer in [0, 36500]");
    EXPECT_ERROR(withRecords(R"({"image_max_gb": 1000001})"),
                 "\"image_max_gb\" must be an integer in [0, 1000000]");
    EXPECT_ERROR(withRecords(R"({"image_max_gb": "20"})"), "[0, 1000000]");
    // records 只能写在顶层。
    EXPECT_ERROR(withStationKeys(R"(, "records": {})"), "unknown key \"records\" in a station");
}

void testLoadFile() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path() / fs::u8path(u8"oi_station_测试");
    fs::create_directories(dir, ec);
    CHECK(!ec);
    const fs::path path = dir / fs::u8path(u8"一号线.station.json");
    {
        std::ofstream out(path, std::ios::binary);
        out << withCamera(kCamera, R"(, "save_images": {"when": "ng", "dir": "ng_images"})");
    }
    oi::StationFile file;
    const oi::Status st = oi::loadStationFile(path.u8string(), &file);
    CHECK(st.ok());
    if (st.ok() && file.stations.size() == 1) {
        CHECK(samePath(file.stations[0].flow_path, dir / "top.json"));
        CHECK(samePath(file.stations[0].save_dir, dir / "ng_images"));
    } else {
        std::cerr << st.message() << "\n";
    }

    // 文件内容有错：消息以文件路径开头，带行号。
    {
        std::ofstream out(path, std::ios::binary);
        out << withStationKeys(R"(, "grab_timeout_ms": 0)");
    }
    const oi::Status bad = oi::loadStationFile(path.u8string(), &file);
    CHECK(bad.code() == oi::StatusCode::kInvalidArgument);
    CHECK(bad.message().rfind(path.u8string(), 0) == 0);
    CHECK(contains(bad.message(), "line 1"));

    const oi::Status missing = oi::loadStationFile((dir / "missing.json").u8string(), &file);
    CHECK(missing.code() == oi::StatusCode::kNotFound);
    CHECK(contains(missing.message(), "missing.json"));
    CHECK(oi::loadStationFile(path.u8string(), nullptr).code() == oi::StatusCode::kInvalidArgument);

    fs::remove_all(dir, ec);
}

}  // namespace

int main() {
    testMinimalDefaults();
    testFullFile();
    testBomAndUnchangedOnFailure();
    testTopLevelErrors();
    testStationErrors();
    testCameraErrors();
    testSeveralCameras();
    testFeatureErrors();
    testSaveImagesErrors();
    testRecords();
    testLoadFile();
    if (g_failures == 0) std::cout << "all station file tests passed\n";
    return g_failures;
}
