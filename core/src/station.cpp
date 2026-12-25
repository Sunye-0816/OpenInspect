// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 工位文件的解析（oi/station.h）。格式见 docs/ARCHITECTURE.md 的“工位文件”一节。
#include "oi/station.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "json.h"

namespace oi {
namespace {

constexpr const char* kFormatName = "openinspect.station";
// 版本 2 只比版本 1 多了一个工位几台相机。
constexpr std::int64_t kMinFormatVersion = 1;
constexpr std::int64_t kMaxFormatVersion = 2;
constexpr const char* kCameraDriverPrefix = "acquire.";

// 各个整数字段的取值范围。
constexpr std::int64_t kMaxBufferCount = 1024;
constexpr std::int64_t kMinGrabTimeoutMs = 10;
constexpr std::int64_t kMaxGrabTimeoutMs = 60000;
constexpr std::int64_t kMaxPairWindowMs = 10000;
constexpr std::int64_t kMinReconnectIntervalMs = 100;
constexpr std::int64_t kMaxReconnectIntervalMs = 600000;
constexpr std::int64_t kMaxSoftwareTriggerIntervalMs = 3600000;
constexpr std::int64_t kMaxSaveFiles = 100000000;
constexpr std::int64_t kMaxSaveOkEvery = 1000000;
constexpr std::int64_t kMaxKeepDays = 36500;
constexpr std::int64_t kMaxImageGb = 1000000;

Status invalid(const json::Value& at, const std::string& message) {
    return {StatusCode::kInvalidArgument, at.position() + ": " + message};
}

// 工位 ID 和流程输入名：字母、数字、下划线，不以数字开头（和流程的节点 ID 相同）。
bool isValidId(const std::string& id) {
    if (id.empty()) return false;
    for (std::size_t i = 0; i < id.size(); ++i) {
        const char c = id[i];
        const bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        const bool digit = c >= '0' && c <= '9';
        if (!alpha && !(digit && i > 0)) return false;
    }
    return true;
}

std::string inQuotes(const std::string& s) { return "\"" + s + "\""; }

Status checkKeys(const json::Value& object, const std::set<std::string>& allowed,
                 const std::string& what) {
    for (const auto& member : object.asObject()) {
        if (allowed.count(member.first) == 0) {
            return invalid(member.second, "unknown key " + inQuotes(member.first) + " in " + what);
        }
    }
    return Status::Ok();
}

// 必填、非空的字符串。
Status requiredString(const json::Value& object, const char* key, const std::string& what,
                      std::string* out) {
    const json::Value* v = object.find(key);
    if (v == nullptr) return invalid(object, what + " is missing " + inQuotes(key));
    if (!v->isString() || v->asString().empty()) {
        return invalid(*v, what + " " + inQuotes(key) + " must be a non-empty string");
    }
    *out = v->asString();
    return Status::Ok();
}

// 可选的整数，必须在 [lo, hi] 里；没写时 *out 保持默认值。
Status optionalInt(const json::Value& object, const char* key, const std::string& what,
                   std::int64_t lo, std::int64_t hi, int* out) {
    const json::Value* v = object.find(key);
    if (v == nullptr) return Status::Ok();
    if (!v->isInt() || v->asInt() < lo || v->asInt() > hi) {
        return invalid(*v, what + " " + inQuotes(key) + " must be an integer in [" +
                               std::to_string(lo) + ", " + std::to_string(hi) + "]");
    }
    *out = static_cast<int>(v->asInt());
    return Status::Ok();
}

// 相对路径按 base_dir 解析成绝对路径；base_dir 为空或已经是绝对路径时原样返回。
std::string resolvePath(const std::string& path, const std::string& base_dir) {
    if (base_dir.empty()) return path;
    const std::filesystem::path p = std::filesystem::u8path(path);
    if (!p.is_relative()) return path;
    return (std::filesystem::u8path(base_dir) / p).lexically_normal().u8string();
}

Status parseFeatures(const json::Value& v, const std::string& what,
                     std::vector<StationFeature>* out) {
    if (!v.isArray()) {
        return invalid(v,
                       what + " \"features\" must be an array of {\"name\": ..., \"value\": ...}");
    }
    for (const json::Value& item : v.asArray()) {
        if (!item.isObject()) {
            return invalid(
                item, what + ": each feature must be an object {\"name\": ..., \"value\": ...}");
        }
        Status st = checkKeys(item, {"name", "value"}, "a feature");
        if (!st.ok()) return st;
        StationFeature feature;
        st = requiredString(item, "name", what + " feature", &feature.name);
        if (!st.ok()) return st;
        const json::Value* value = item.find("value");
        if (value == nullptr) {
            return invalid(item,
                           what + " feature " + inQuotes(feature.name) + " is missing \"value\"");
        }
        if (!value->isString()) {
            return invalid(*value, what + " feature " + inQuotes(feature.name) +
                                       " value must be a string (GenICam values are written as "
                                       "strings, e.g. \"5000\")");
        }
        feature.value = value->asString();
        out->push_back(std::move(feature));
    }
    return Status::Ok();
}

Status parseCamera(const json::Value& v, const std::string& station_label, StationCamera* out) {
    if (!v.isObject()) return invalid(v, station_label + ": each camera must be an object");
    Status st = checkKeys(v,
                          {"input", "driver", "id", "buffer_count", "options", "features",
                           "trigger", "software_trigger_interval_ms", "description"},
                          "a camera");
    if (!st.ok()) return st;

    StationCamera camera;
    const std::string what = station_label + " camera";
    if (const json::Value* input = v.find("input")) {
        if (!input->isString() || !isValidId(input->asString())) {
            return invalid(*input, what +
                                       " \"input\" must be a flow input name (letters, digits "
                                       "and underscores, not starting with a digit)");
        }
        camera.input = input->asString();
    }
    st = requiredString(v, "driver", what, &camera.driver);
    if (!st.ok()) return st;
    if (camera.driver.rfind(kCameraDriverPrefix, 0) != 0) {
        return invalid(*v.find("driver"), what +
                                              " \"driver\" must be a camera driver name such as "
                                              "\"acquire.aravis\"");
    }
    st = requiredString(v, "id", what, &camera.open.id);
    if (!st.ok()) return st;
    st = optionalInt(v, "buffer_count", what, 0, kMaxBufferCount, &camera.open.buffer_count);
    if (!st.ok()) return st;
    if (const json::Value* options = v.find("options")) {
        if (!options->isObject()) return invalid(*options, what + " \"options\" must be an object");
        for (const auto& member : options->asObject()) {
            if (member.first.empty()) {
                return invalid(member.second, what + " option names must not be empty");
            }
            if (!member.second.isString()) {
                return invalid(member.second,
                               what + " option " + inQuotes(member.first) + " must be a string");
            }
            camera.open.options[member.first] = member.second.asString();
        }
    }
    if (const json::Value* features = v.find("features")) {
        st = parseFeatures(*features, what, &camera.features);
        if (!st.ok()) return st;
    }
    if (const json::Value* trigger = v.find("trigger")) {
        if (trigger->isString() && trigger->asString() == "command") {
            camera.trigger = CameraTrigger::kCommand;
        } else if (!trigger->isString() || trigger->asString() != "camera") {
            return invalid(*trigger, what + " \"trigger\" must be \"camera\" or \"command\"");
        }
    }
    st = optionalInt(v, "software_trigger_interval_ms", what, 0, kMaxSoftwareTriggerIntervalMs,
                     &camera.software_trigger_interval_ms);
    if (!st.ok()) return st;
    if (camera.trigger == CameraTrigger::kCommand && camera.software_trigger_interval_ms != 0) {
        return invalid(*v.find("software_trigger_interval_ms"),
                       what +
                           " \"software_trigger_interval_ms\" cannot be used with "
                           "\"trigger\": \"command\"");
    }
    *out = std::move(camera);
    return Status::Ok();
}

Status parseSaveImages(const json::Value& v, const std::string& station_label,
                       const std::string& base_dir, StationConfig* out) {
    const std::string what = station_label + " \"save_images\"";
    if (!v.isObject()) return invalid(v, what + " must be an object");
    Status st = checkKeys(v, {"when", "dir", "max_files", "ok_every"}, what);
    if (!st.ok()) return st;
    std::string when;
    st = requiredString(v, "when", what, &when);
    if (!st.ok()) return st;
    if (when == "never") {
        out->save_when = SaveImagesWhen::kNever;
    } else if (when == "ng") {
        out->save_when = SaveImagesWhen::kNg;
    } else if (when == "all") {
        out->save_when = SaveImagesWhen::kAll;
    } else {
        return invalid(*v.find("when"), what + " \"when\" must be \"never\", \"ng\" or \"all\"");
    }
    if (v.find("dir") != nullptr || out->save_when != SaveImagesWhen::kNever) {
        std::string dir;
        st = requiredString(v, "dir", what, &dir);
        if (!st.ok()) return st;
        out->save_dir = resolvePath(dir, base_dir);
    }
    st = optionalInt(v, "max_files", what, 0, kMaxSaveFiles, &out->save_max_files);
    if (!st.ok()) return st;
    st = optionalInt(v, "ok_every", what, 0, kMaxSaveOkEvery, &out->save_ok_every);
    if (!st.ok()) return st;
    // "all" 本来就存每一件，"never" 什么都不存，抽样只对 "ng" 有意义。
    // 写了不起作用的值多半是写错了，报错。
    if (out->save_ok_every != 0 && out->save_when != SaveImagesWhen::kNg) {
        return invalid(*v.find("ok_every"), what + " \"ok_every\" needs \"when\": \"ng\"");
    }
    return Status::Ok();
}

// 顶层的 records：运行记录和记录里的图保留多久（任务 026）。
Status parseRecords(const json::Value& v, RecordsConfig* out) {
    const std::string what = "\"records\"";
    if (!v.isObject()) return invalid(v, what + " must be an object");
    Status st = checkKeys(v, {"keep_days", "image_keep_days", "image_max_gb"}, what);
    if (!st.ok()) return st;
    RecordsConfig records;
    st = optionalInt(v, "keep_days", what, 0, kMaxKeepDays, &records.keep_days);
    if (!st.ok()) return st;
    st = optionalInt(v, "image_keep_days", what, 0, kMaxKeepDays, &records.image_keep_days);
    if (!st.ok()) return st;
    st = optionalInt(v, "image_max_gb", what, 0, kMaxImageGb, &records.image_max_gb);
    if (!st.ok()) return st;
    *out = records;
    return Status::Ok();
}

// 两个名字用在文件名里会不会是同一个：Windows 和 macOS
// 的文件名不分大小写。名字里只有字母、数字、下划线。
bool sameFileName(const std::string& a, const std::string& b) {
    const auto lower = [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    };
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
                                              [&](char x, char y) { return lower(x) == lower(y); });
}

// 一个工位的相机数组。几台相机拍同一个工件，所以各自放进流程的一个输入，拍照方式都一样。
// 输入的名字还用在存图的文件名里，所以只差大小写也不行。
Status parseCameras(const json::Value& v, const std::string& label, std::int64_t version,
                    std::vector<StationCamera>* out) {
    if (!v.isArray()) return invalid(v, label + " \"cameras\" must be an array");
    const std::size_t count = v.asArray().size();
    if (count == 0) return invalid(v, label + " must have at least one camera");
    if (count > 1 && version < 2) {
        return invalid(v, label + " has " + std::to_string(count) +
                              " cameras; several cameras in one station need \"version\": 2");
    }
    if (count > kMaxStationCameras) {
        return invalid(
            v, label + " must have at most " + std::to_string(kMaxStationCameras) + " cameras");
    }
    std::vector<StationCamera> cameras;
    for (const json::Value& item : v.asArray()) {
        StationCamera camera;
        const Status st = parseCamera(item, label, &camera);
        if (!st.ok()) return st;
        for (const StationCamera& other : cameras) {
            if (sameFileName(other.input, camera.input)) {
                return invalid(
                    item, label + " has two cameras with \"input\": " + inQuotes(camera.input) +
                              "; each camera needs its own flow input (upper and lower "
                              "case count as the same)");
            }
        }
        if (!cameras.empty()) {
            const StationCamera& first = cameras.front();
            if (first.trigger != camera.trigger ||
                first.software_trigger_interval_ms != camera.software_trigger_interval_ms) {
                return invalid(item, label +
                                         ": all cameras of a station must have the same "
                                         "\"trigger\" and \"software_trigger_interval_ms\"");
            }
        }
        cameras.push_back(std::move(camera));
    }
    *out = std::move(cameras);
    return Status::Ok();
}

Status parseStation(const json::Value& v, const std::string& base_dir, std::int64_t version,
                    StationConfig* out) {
    if (!v.isObject()) return invalid(v, "each station must be an object");
    Status st = checkKeys(v,
                          {"id", "flow", "cameras", "pair_window_ms", "grab_timeout_ms",
                           "reconnect_interval_ms", "save_images", "description", "ui"},
                          "a station");
    if (!st.ok()) return st;

    StationConfig station;
    const json::Value* id = v.find("id");
    if (id == nullptr) return invalid(v, "a station is missing \"id\"");
    if (!id->isString() || !isValidId(id->asString())) {
        return invalid(*id,
                       "station \"id\" must use letters, digits and underscores and not start "
                       "with a digit");
    }
    station.id = id->asString();
    const std::string label = "station " + inQuotes(station.id);

    std::string flow;
    st = requiredString(v, "flow", label, &flow);
    if (!st.ok()) return st;
    station.flow_path = resolvePath(flow, base_dir);

    const json::Value* cameras = v.find("cameras");
    if (cameras == nullptr) return invalid(v, label + " is missing \"cameras\"");
    st = parseCameras(*cameras, label, version, &station.cameras);
    if (!st.ok()) return st;

    st = optionalInt(v, "pair_window_ms", label, 1, kMaxPairWindowMs, &station.pair_window_ms);
    if (!st.ok()) return st;
    // 只有一台相机时不起作用，多半是写错了。
    if (const json::Value* window = v.find("pair_window_ms")) {
        if (station.cameras.size() < 2) {
            return invalid(*window, label + " \"pair_window_ms\" needs more than one camera");
        }
    }
    st = optionalInt(v, "grab_timeout_ms", label, kMinGrabTimeoutMs, kMaxGrabTimeoutMs,
                     &station.grab_timeout_ms);
    if (!st.ok()) return st;
    st = optionalInt(v, "reconnect_interval_ms", label, kMinReconnectIntervalMs,
                     kMaxReconnectIntervalMs, &station.reconnect_interval_ms);
    if (!st.ok()) return st;
    if (const json::Value* save = v.find("save_images")) {
        st = parseSaveImages(*save, label, base_dir, &station);
        if (!st.ok()) return st;
    }
    *out = std::move(station);
    return Status::Ok();
}

Status buildStationFile(const json::Value& root, const std::string& base_dir, StationFile* out) {
    if (!root.isObject()) return invalid(root, "a station file must be a JSON object");
    Status st =
        checkKeys(root, {"format", "version", "name", "description", "ui", "stations", "records"},
                  "the station file");
    if (!st.ok()) return st;

    const json::Value* format = root.find("format");
    if (format == nullptr || !format->isString() || format->asString() != kFormatName) {
        return invalid(format != nullptr ? *format : root,
                       std::string("\"format\" must be \"") + kFormatName + "\"");
    }
    const json::Value* version = root.find("version");
    if (version == nullptr || !version->isInt()) {
        return invalid(version != nullptr ? *version : root, "\"version\" must be an integer");
    }
    if (version->asInt() < kMinFormatVersion || version->asInt() > kMaxFormatVersion) {
        return invalid(*version, "unsupported station file version " +
                                     std::to_string(version->asInt()) + " (this build reads " +
                                     std::to_string(kMinFormatVersion) + " to " +
                                     std::to_string(kMaxFormatVersion) + ")");
    }

    StationFile file;
    if (const json::Value* name = root.find("name")) {
        if (!name->isString()) return invalid(*name, "\"name\" must be a string");
        file.name = name->asString();
    }
    if (const json::Value* records = root.find("records")) {
        st = parseRecords(*records, &file.records);
        if (!st.ok()) return st;
    }

    const json::Value* stations = root.find("stations");
    if (stations == nullptr) return invalid(root, "the station file is missing \"stations\"");
    if (!stations->isArray() || stations->asArray().empty()) {
        return invalid(*stations, "\"stations\" must be a non-empty array");
    }

    std::set<std::string> ids;
    // 同一台相机（驱动名和 ID 都相同）只能写一次：key 为 "<驱动>\n<ID>"，值为工位 ID。
    std::vector<std::pair<std::string, std::string>> camera_owners;
    for (const json::Value& item : stations->asArray()) {
        StationConfig station;
        st = parseStation(item, base_dir, version->asInt(), &station);
        if (!st.ok()) return st;
        if (!ids.insert(station.id).second) {
            return invalid(*item.find("id"), "duplicate station id " + inQuotes(station.id));
        }
        for (std::size_t i = 0; i < station.cameras.size(); ++i) {
            const StationCamera& camera = station.cameras[i];
            const std::string key = camera.driver + "\n" + camera.open.id;
            for (const auto& owner : camera_owners) {
                if (owner.first == key) {
                    const json::Value& at = *item.find("cameras")->asArray()[i].find("id");
                    if (owner.second == station.id) {
                        return invalid(at, "camera " + inQuotes(camera.open.id) + " (driver " +
                                               inQuotes(camera.driver) +
                                               ") is listed twice in station " +
                                               inQuotes(station.id));
                    }
                    return invalid(at, "camera " + inQuotes(camera.open.id) + " (driver " +
                                           inQuotes(camera.driver) + ") is used by both station " +
                                           inQuotes(owner.second) + " and station " +
                                           inQuotes(station.id));
                }
            }
            camera_owners.emplace_back(key, station.id);
        }
        file.stations.push_back(std::move(station));
    }
    *out = std::move(file);
    return Status::Ok();
}

}  // namespace

Status parseStationFile(const std::string& json_text, const std::string& base_dir,
                        StationFile* out) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "parseStationFile: out is null"};
    try {
        json::Value root;
        Status st = json::parse(json_text, &root);
        if (!st.ok()) return st;
        StationFile file;
        st = buildStationFile(root, base_dir, &file);
        if (!st.ok()) return st;
        *out = std::move(file);
        return Status::Ok();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, std::string("failed to parse station file: ") + e.what()};
    }
}

Status loadStationFile(const std::string& utf8_path, StationFile* out) {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "loadStationFile: out is null"};
    try {
        const std::filesystem::path path = std::filesystem::u8path(utf8_path);
        std::ifstream file(path, std::ios::binary);
        if (!file) return {StatusCode::kNotFound, "cannot open station file " + utf8_path};
        const std::string text((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
        Status st = parseStationFile(text, path.parent_path().u8string(), out);
        if (!st.ok()) return {st.code(), utf8_path + ": " + st.message()};
        return Status::Ok();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, utf8_path + ": " + e.what()};
    }
}

}  // namespace oi
