// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 在界面里标注（docs/api/service-api.md 3.23）的测试。退出码 = 失败的检查数。
// 1. 只有图片的数据集：标、清掉、改类别，重新打开以后还在；图不见了；别的程序改了文件。
// 2. 传上来的标注：没检查过不给标，第一次存时转成一份，原来的留着；存到一半断了接着做。
// 3. 自动标的：等人确认，确认、丢掉、重新标；人标好的不动；类别删了跟着没。
// 4. 起服务调接口：版本、错误、角色、审计日志、读图片。
#include <httplib.h>

#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "dataset_store.h"
#include "label_store.h"
#include "run_test_support.h"
#include "station_server.h"

namespace {

using namespace station_test;
using oi::StatusCode;
using oi::station::DatasetInfo;
using oi::station::DatasetStore;
using oi::station::LabelStore;

Json boxObject(int class_id, const std::vector<double>& box) {
    return {{"class_id", class_id}, {"box", box}};
}

Json labelsBody(const std::vector<Json>& objects) {
    return {{"width", 100}, {"height", 80}, {"objects", objects}};
}

Json classesBody(const std::vector<Json>& classes) {
    Json body;
    body["classes"] = classes;
    return body;
}

Json newClass(const std::string& name) { return {{"id", nullptr}, {"name", name}}; }

// 一个数据集，和标注它的几个操作；每个操作都检查返回的 reason。
struct Labeler {
    std::shared_ptr<DatasetStore> datasets;
    LabelStore store;
    std::string name;

    Labeler(const fs::path& root, std::string dataset)
        : datasets(std::make_shared<DatasetStore>(root.u8string())),
          store(datasets),
          name(std::move(dataset)) {}

    Json images(const std::string& expected = "") {
        Json out;
        std::string reason;
        CHECK(store.images(name, &out, &reason).ok() == expected.empty() && reason == expected);
        return out;
    }
    Json labels(const std::string& path, const std::string& expected = "") {
        Json out;
        std::string reason;
        const auto st = store.labels(name, path, &out, &reason);
        CHECK(st.ok() == expected.empty() && reason == expected);
        return out;
    }
    void put(const std::string& path, const std::vector<Json>& objects,
             const std::string& expected = "") {
        const Json now = labels(path);
        Json out;
        int bad = 0;
        std::string reason;
        const auto st = store.putLabels(name, path, now.value("revision", ""), labelsBody(objects),
                                        &out, &bad, &reason);
        CHECK(st.ok() == expected.empty() && reason == expected);
        if (st.ok()) CHECK(out["revision"] == labels(path)["revision"]);
    }
    void clear(const std::string& path) {
        std::string reason;
        CHECK(store.clearLabels(name, path, &reason).ok());
    }
    Json putClasses(const std::vector<Json>& classes) {
        Json out, changes;
        std::string reason;
        CHECK(store
                  .putClasses(name, images()["revision"].get<std::string>(), classesBody(classes),
                              &out, &changes, &reason)
                  .ok());
        return out["classes"];
    }
    // 每张图一项，如 "a.png labeled 2"。
    std::vector<std::string> states() {
        std::vector<std::string> list;
        const Json all = images();
        for (const Json& j : all["images"]) {
            list.push_back(j["path"].get<std::string>() + " " + j["state"].get<std::string>() +
                           " " + std::to_string(j["objects"].get<int>()));
        }
        return list;
    }
};

using Strings = std::vector<std::string>;

void createDataset(DatasetStore& store, const std::string& name, const std::string& kind) {
    DatasetInfo info;
    std::string reason;
    CHECK(store.create(name, kind, &info, &reason).ok() && !info.labeled_here);
}

void testFreshDataset() {
    TempDir dir;
    Labeler part(dir.path, "零件A");
    part.images("dataset_not_found");
    createDataset(*part.datasets, "零件A", "labeled");
    createDataset(*part.datasets, "良品", "good_defect");
    const fs::path root = dir.path / fs::u8path("零件A");
    CHECK(part.images()["images"].empty() && part.images()["classes"].empty());
    for (const char* path : {"files/images/1.png", "files/images/图 2.jpg", "files/3.bmp"}) {
        fs::create_directories((root / fs::u8path(path)).parent_path());
        writeFile(root / fs::u8path(path), "x");
    }
    // LabelImg 自带的类别表不算标注，第一次存的时候挪走。
    writeFile(root / "files" / "images" / "classes.txt", "dog\n");
    CHECK(part.states() == Strings({"3.bmp unlabeled 0", "images/1.png unlabeled 0",
                                    "images/图 2.jpg unlabeled 0"}));
    Json j = part.labels("images/1.png");
    CHECK(j["state"] == "unlabeled" && j["width"].is_null() && j["objects"].empty());

    j = part.putClasses({newClass("划痕"), newClass("压伤")});
    CHECK(j.size() == 2 && j[1]["id"] == 2 && j[1]["name"] == "压伤");
    part.put("images/图 2.jpg", {boxObject(1, {1, 2, 3, 4}), boxObject(2, {5, 6, 7, 8})});
    part.put("3.bmp", {});
    part.put("images/1.png", {boxObject(3, {1, 2, 3, 4})}, "bad_labels");
    const Strings marked = {"3.bmp labeled 0", "images/1.png unlabeled 0",
                            "images/图 2.jpg labeled 2"};
    CHECK(part.states() == marked);
    j = part.labels("images/图 2.jpg");
    CHECK(j["path"] == "images/图 2.jpg" && j["width"] == 100 && j["height"] == 80);
    CHECK(j["objects"][1]["box"] == Json({5.0, 6.0, 7.0, 8.0}));
    CHECK(j["objects"][1]["score"].is_null() && j["objects"][1]["polygons"].empty());
    CHECK(fs::exists(root / "original-labels" / "images" / "classes.txt") &&
          !fs::exists(root / "files" / "images" / "classes.txt"));

    // 重新打开还在，类别的编号不重用。
    Labeler again(dir.path, "零件A");
    CHECK(again.states() == marked);
    CHECK(again.labels("images/图 2.jpg") == j);
    again.putClasses(
        {{{"id", 1}, {"name", "划伤"}}, {{"id", 2}, {"name", "压伤"}}, newClass("孔")});
    j = again.putClasses({{{"id", 1}, {"name", "划伤"}}, {{"id", 2}, {"name", "压伤"}}});
    j = Labeler(dir.path, "零件A").putClasses({j[0], j[1], newClass("缺料")});
    CHECK(j[2]["id"] == 4 && j[0]["objects"] == 1);

    // part 记着的是旧的：文件变了就重新读。
    CHECK(part.images()["classes"] == j);

    // 界面里标过以后只能再放图片。
    DatasetInfo info;
    std::string reason;
    CHECK(part.datasets->find("零件A", &info) && info.labeled_here && info.file_count == 4);
    CHECK(oi::station::datasetJson(info, false)["labeled_here"] == true);
    for (const char* path : {"labels/1.txt", "annotations.json"}) {
        CHECK(part.datasets->putFile("零件A", path, "x", &reason).code() ==
                  StatusCode::kFailedPrecondition &&
              reason == "labeled_here");
    }
    CHECK(part.datasets->putFile("零件A", "images/4.png", "x", &reason).ok());

    // 图不见了：列出来，能去掉它的标注；没标过的清了也没事。
    fs::remove(root / "files" / "3.bmp");
    part.labels("3.bmp", "file_not_found");
    CHECK(part.states() == Strings({"3.bmp missing 0", "images/1.png unlabeled 0",
                                    "images/4.png unlabeled 0", "images/图 2.jpg labeled 2"}));
    part.clear("3.bmp");
    part.clear("images/图 2.jpg");
    part.clear("images/1.png");
    part.clear("../dataset.json");
    CHECK(part.states() == Strings({"images/1.png unlabeled 0", "images/4.png unlabeled 0",
                                    "images/图 2.jpg unlabeled 0"}));
    for (const char* path : {"../dataset.json", "", "images", "images/5.png", "annotations.json"}) {
        part.labels(path, "file_not_found");
    }

    part.name = "良品";
    part.images("dataset_mismatch");
}

void testImportedLabels() {
    TempDir dir;
    Labeler part(dir.path, "yolo");
    createDataset(*part.datasets, "yolo", "labeled");
    const fs::path root = dir.path / "yolo";
    fs::create_directories(root / "files" / "images");
    fs::create_directories(root / "files" / "labels");
    writeFile(root / "files" / "images" / "1.png", "x");
    writeFile(root / "files" / "images" / "2.png", "x");
    writeFile(root / "files" / "labels" / "1.txt", "0 0.5 0.5 0.1 0.1");
    writeFile(root / "files" / "classes.txt", "hole");
    part.images("dataset_not_ready");

    // 检查通过：训练程序写了一份 COCO。
    const auto check = [&](bool ok) {
        const fs::path coco = dir.path / ".tmp-coco";
        fs::create_directories(coco);
        writeFile(coco / "annotations.json", R"({
          "images": [{"id": 0, "file_name": "images/1.png", "width": 100, "height": 80}],
          "annotations": [{"id": 1, "image_id": 0, "category_id": 0, "bbox": [45, 36, 10, 8]}],
          "categories": [{"id": 0, "name": "hole"}]})");
        DatasetInfo info;
        CHECK(part.datasets->find("yolo", &info));
        CHECK(
            part.datasets
                ->saveCheck("yolo", info.fingerprint, ok, Json::object(), ok ? coco.u8string() : "")
                .ok());
    };
    check(false);
    part.images("dataset_not_ready");
    check(true);
    CHECK(part.states() == Strings({"images/1.png labeled 1", "images/2.png unlabeled 0"}));
    CHECK(part.images()["classes"][0]["name"] == "hole");
    DatasetInfo info;
    CHECK(part.datasets->find("yolo", &info) && info.state == "ready" && !info.labeled_here);

    // 第一次存：转成一份，原来的留着，数据集要再检查一遍。
    part.put("images/2.png", {boxObject(1, {0, 0, 9, 9})});
    CHECK(part.datasets->find("yolo", &info) && info.state == "unchecked" && info.labeled_here &&
          info.file_count == 3);
    CHECK(fileText(root / "original-labels" / "labels" / "1.txt") == "0 0.5 0.5 0.1 0.1");
    CHECK(fileText(root / "original-labels" / "classes.txt") == "hole");
    CHECK(!fs::exists(root / "files" / "labels") && !fs::exists(root / "files" / "classes.txt"));
    CHECK(part.states() == Strings({"images/1.png labeled 1", "images/2.png labeled 1"}));

    // 存到一半断了：新的写好了，旧的还没删完，也没记下 labeled_here。
    writeFile(root / "dataset.json", R"({"kind": "labeled"})");
    writeFile(root / "files" / "1.txt", "0 0.1 0.1 0.1 0.1");
    Labeler again(dir.path, "yolo");
    CHECK(again.states() == part.states());
    again.put("images/2.png", {});
    CHECK(again.states() == Strings({"images/1.png labeled 1", "images/2.png labeled 0"}));
    CHECK(again.datasets->find("yolo", &info) && info.labeled_here && info.file_count == 3);
    CHECK(!fs::exists(root / "original-labels" / "1.txt"));

    // 有人直接换成了别的软件的标注：当成没检查过的。
    writeFile(root / "files" / "annotations.json", R"({"images": []})");
    again.images("dataset_not_ready");
    // 坏了的也不会当成一张都没标。
    writeFile(root / "files" / "annotations.json", R"({"info": {"format": "openinspect.labels"}})");
    again.images("dataset_not_ready");
}

// 传上来的叫 Annotations.json：Windows、macOS 不分大小写，它就是要写的 annotations.json，不能当成
// 旧的删掉。分大小写的系统上是两个文件，旧的照样删掉。
void testUploadedLabelsDifferOnlyInCase() {
    TempDir dir;
    Labeler part(dir.path, "coco");
    createDataset(*part.datasets, "coco", "labeled");
    const fs::path files = dir.path / "coco" / "files";
    fs::create_directories(files);
    writeFile(files / "1.png", "x");
    writeFile(files / "Annotations.json", R"({"images": []})");
    const fs::path coco = dir.path / ".tmp-coco";
    fs::create_directories(coco);
    writeFile(coco / "annotations.json", R"({
      "images": [{"id": 1, "file_name": "1.png", "width": 100, "height": 80}],
      "annotations": [], "categories": [{"id": 1, "name": "hole"}]})");
    DatasetInfo info;
    CHECK(part.datasets->find("coco", &info));
    CHECK(part.datasets->saveCheck("coco", info.fingerprint, true, Json::object(), coco.u8string())
              .ok());
    part.put("1.png", {boxObject(1, {0, 0, 9, 9})});
    CHECK(Labeler(dir.path, "coco").states() == Strings({"1.png labeled 1"}));
    CHECK(fileText(dir.path / "coco" / "original-labels" / "Annotations.json") ==
          R"({"images": []})");
    CHECK(part.datasets->find("coco", &info) && info.file_count == 2);
}

// 几个线程一起标，一张都不丢。
void testConcurrentSaves() {
    TempDir dir;
    Labeler part(dir.path, "a");
    createDataset(*part.datasets, "a", "labeled");
    std::string why;
    for (int i = 0; i < 40; ++i) {
        CHECK(part.datasets->putFile("a", std::to_string(i) + ".png", "x", &why).ok());
    }
    part.putClasses({newClass("孔")});
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            for (int i = t; i < 40; i += 4) {
                part.put(std::to_string(i) + ".png", {boxObject(1, {1, 1, 5, 5})});
            }
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK(Labeler(dir.path, "a").images()["classes"][0]["objects"] == 40);
}

Json suggestion(const std::string& path, const std::vector<Json>& objects) {
    Json image = labelsBody(objects);
    image["path"] = path;
    for (std::size_t i = 0; i < objects.size(); ++i) image["objects"][i]["score"] = 0.9 - 0.1 * i;
    return image;
}

void testSuggestions() {
    TempDir dir;
    Labeler part(dir.path, "a");
    createDataset(*part.datasets, "a", "labeled");
    std::string reason;
    for (const char* path : {"图/1.png", "2.png", "3.png", "4.png"}) {
        CHECK(part.datasets->putFile("a", path, "x", &reason).ok());
    }
    part.putClasses({newClass("孔"), newClass("划痕")});
    std::vector<std::string> paths;
    std::string files;
    const auto unlabeled = [&](const std::vector<int>& classes) {
        return part.store.unlabeled("a", classes, &paths, &files, &reason);
    };
    const auto suggest = [&](LabelStore& store, const std::vector<Json>& images) {
        Json text, out;
        text["images"] = images;
        CHECK(store.suggest("a", text.dump(), &out).ok());
        return out;
    };
    CHECK(unlabeled({3}).code() == StatusCode::kInvalidArgument && reason.empty());
    part.put("2.png", {});
    CHECK(unlabeled({1, 2}).ok() &&
          paths == std::vector<std::string>({"3.png", "4.png", "图/1.png"}));
    CHECK(fs::equivalent(fs::u8path(files), dir.path / "a" / "files"));

    // 这期间人标好的 2.png 不动；3.png 什么都没找到，还是没标。
    const Json hole = boxObject(1, {10, 10, 20, 20});
    const Json scratch = boxObject(2, {40, 10, 30, 5});
    const Json result =
        suggest(part.store, {suggestion("图/1.png", {hole, scratch}), suggestion("2.png", {hole}),
                             suggestion("3.png", {}), suggestion("4.png", {hole})});
    CHECK(result == Json({{"dataset", "a"}, {"images", 2}, {"objects", 3}}));
    CHECK(part.states() == Strings({"2.png labeled 0", "3.png unlabeled 0", "4.png suggested 1",
                                    "图/1.png suggested 2"}));
    CHECK(part.images()["classes"][0]["objects"] == 0);  // 没确认的不算
    Json j = part.labels("图/1.png");
    CHECK(j["state"] == "suggested" && j["width"] == 100 && j["objects"].size() == 2 &&
          j["objects"][0]["score"] == 0.9 && j["objects"][1]["class_id"] == 2);
    CHECK(part.labels("2.png")["objects"].empty());
    DatasetInfo info;
    CHECK(part.datasets->find("a", &info) && info.file_count == 5);  // 没放在 files/ 里

    // 重新打开还在。确认就是照常存；不要了就回到没标。
    Labeler again(dir.path, "a");
    CHECK(again.labels("图/1.png") == j);
    again.put("图/1.png", {hole});
    CHECK(again.labels("图/1.png")["objects"][0]["score"].is_null());
    again.clear("4.png");
    CHECK(part.states() == Strings({"2.png labeled 0", "3.png unlabeled 0", "4.png unlabeled 0",
                                    "图/1.png labeled 1"}));
    // 标好又清掉的，自动标的也一起没了。
    part.clear("图/1.png");
    CHECK(part.states()[3] == "图/1.png unlabeled 0");

    // 再标一遍换掉以前的；类别删了，它的目标也没了。
    suggest(part.store, {suggestion("3.png", {hole}), suggestion("4.png", {hole, scratch})});
    suggest(part.store, {suggestion("3.png", {})});
    CHECK(part.states()[1] == "3.png unlabeled 0" && part.states()[2] == "4.png suggested 2");
    CHECK(unlabeled({}).ok() && paths.size() == 3);
    part.putClasses({{{"id", 2}, {"name", "划痕"}}});
    CHECK(part.labels("4.png")["objects"].size() == 1);
    CHECK(suggest(part.store, {suggestion("3.png", {hole, scratch})})["objects"] == 1);

    // 训练程序写坏了的不收，以前的还在。
    Json bad = suggestion("4.png", {scratch});
    bad["objects"][0].erase("score");
    Json out, text;
    text["images"] = std::vector<Json>{bad};
    CHECK(!part.store.suggest("a", text.dump(), &out).ok());
    CHECK(!part.store.suggest("a", "[]", &out).ok());
    text["images"] = std::vector<Json>{suggestion("../1.png", {scratch})};
    CHECK(!part.store.suggest("a", text.dump(), &out).ok());
    CHECK(part.states()[2] == "4.png suggested 1");
    writeFile(dir.path / "a" / "suggestions.json", "{");
    CHECK(part.states()[2] == "4.png unlabeled 0");
}

void testServer() {
    TempDir dir;
    const fs::path station_path = dir.path / "station.json";
    writeStationFile(station_path, {station("top", "cam_a")});
    writeUsersFile(dir.path / "users.json");
    const fs::path training = dir.path / "data" / "training";
    fs::create_directories(training);
    const Json environment = {
        {"format", "openinspect.training"}, {"version", 1}, {"dir", training.u8string()}};
    writeFile(dir.path / "data" / "training.json", environment.dump());
    oi::station::StationServerOptions options;
    options.station_file = station_path.u8string();
    options.users_file = (dir.path / "users.json").u8string();
    options.data_dir = (dir.path / "data").u8string();
    oi::station::StationServer server(testRegistry(), options);
    CHECK(server.start("127.0.0.1", 0).ok());
    httplib::Client cli("127.0.0.1", server.port());
    const httplib::Headers eng = bearer(loginToken(cli, "zhang"));
    const httplib::Headers viewer = bearer(loginToken(cli, "wang"));
    const std::string part = "/api/v1/training/datasets/part";
    const std::string labels = part + "/labels?path=images/1.png";
    const auto put = [&](const std::string& url, const std::string& revision, const Json& body) {
        httplib::Headers headers = eng;
        if (!revision.empty()) headers.emplace("If-Match", "\"" + revision + "\"");
        return cli.Put(url, headers, body.dump(), "application/json");
    };
    CHECK(cli.Post("/api/v1/training/datasets", eng, R"({"name": "part", "kind": "labeled"})",
                   "application/json")
              ->status == 200);
    const std::string octet = "application/octet-stream";
    CHECK(cli.Put(part + "/files?path=images/1.png", eng, "PNG", octet)->status == 204);
    CHECK(cli.Put(part + "/files?path=2.pgm", eng, "P5", octet)->status == 204);

    // 读图片。
    auto res = cli.Get(part + "/files?path=images/1.png", eng);
    CHECK(res && res->status == 200 && res->body == "PNG" &&
          res->get_header_value("Content-Type") == "image/png");
    res = cli.Get(part + "/files?path=2.pgm", eng);
    CHECK(res && res->get_header_value("Content-Type") == octet);
    checkError(cli.Get(part + "/files?path=..%2Fdataset.json", eng), 400, "InvalidArgument",
               "bad_path", "escape");
    checkError(cli.Get(part + "/files?path=3.png", eng), 404, "NotFound", "file_not_found", "gone");
    checkError(cli.Get("/api/v1/training/datasets/x/files?path=3.png", eng), 404, "NotFound",
               "dataset_not_found", "no dataset");
    checkError(cli.Get(part + "/files?path=2.pgm", viewer), 403, "PermissionDenied", "", "viewer");

    // 类别。
    Json j = parseBody(cli.Get(part + "/images", eng));
    CHECK(j["images"].size() == 2 && j["classes"].empty());
    const Json classes = classesBody({newClass("划痕")});
    checkError(put(part + "/classes", "", classes), 428, "FailedPrecondition", "revision_required",
               "classes without If-Match");
    res = put(part + "/classes", j["revision"].get<std::string>(), classes);
    CHECK(res && res->status == 200 && parseBody(res)["classes"][0]["name"] == "划痕");
    checkError(put(part + "/classes", j["revision"].get<std::string>(), classes), 412,
               "FailedPrecondition", "revision_mismatch", "stale classes");

    // 标一张；别人先存了就要重新读。
    res = cli.Get(labels, eng);
    j = parseBody(res);
    const std::string before = j["revision"].get<std::string>();
    CHECK(res->get_header_value("ETag") == "\"" + before + "\"" && j["state"] == "unlabeled");
    const Json good = labelsBody({boxObject(1, {1, 2, 3, 4})});
    checkError(put(labels, "", good), 428, "FailedPrecondition", "revision_required", "no match");
    res = put(labels, before, labelsBody({good["objects"][0], boxObject(9, {1, 2, 3, 4})}));
    checkError(res, 400, "InvalidArgument", "bad_labels", "bad object");
    CHECK(parseBody(res)["object"] == 1);
    res = put(labels, before, Json::array());
    checkError(res, 400, "InvalidArgument", "bad_labels", "bad body");
    CHECK(!parseBody(res).contains("object"));
    res = put(labels, before, good);
    CHECK(res && res->status == 200 && res->has_header("ETag"));
    const std::string saved = parseBody(res)["revision"].get<std::string>();
    checkError(put(labels, before, good), 412, "FailedPrecondition", "revision_mismatch", "stale");
    CHECK(parseBody(cli.Get(labels, eng))["revision"] == saved);
    checkError(cli.Put(labels, viewer, good.dump(), "application/json"), 403, "PermissionDenied",
               "", "viewer put");
    j = parseBody(cli.Get(part, eng))["dataset"];
    CHECK(j["labeled_here"] == true && j["state"] == "unchecked");
    checkError(cli.Put(part + "/files?path=a.txt", eng, "x", octet), 409, "FailedPrecondition",
               "labeled_here", "labels upload");
    j = parseBody(cli.Get(part + "/images", eng));
    CHECK(j["images"][1]["state"] == "labeled" && j["classes"][0]["objects"] == 1);
    checkError(put(part + "/classes", j["revision"].get<std::string>(), classesBody({})), 409,
               "FailedPrecondition", "class_in_use", "class in use");
    for (int i = 0; i < 2; ++i) CHECK(cli.Delete(labels, eng)->status == 204);
    CHECK(parseBody(cli.Get(labels, eng))["state"] == "unlabeled");

    // 只有改类别写审计日志。
    Strings audit;
    for (const auto& e : readAuditFile(dir.path / "data" / "audit.jsonl")) {
        const std::string action = e["action"].get<std::string>();
        if (action.compare(0, 9, "training.") != 0) continue;
        audit.push_back(action.substr(9) + " " + e["result"].get<std::string>());
        if (e["result"] == "ok" && action == "training.classes_replace") {
            CHECK(e["target"] == "part" && e["detail"]["added"][0] == "划痕");
        }
    }
    CHECK(audit ==
          Strings({"dataset_create ok", "classes_replace FailedPrecondition", "classes_replace ok",
                   "classes_replace FailedPrecondition", "classes_replace FailedPrecondition"}));
    server.stop();
}

}  // namespace

int main() {
    RUN_TEST(testFreshDataset);
    RUN_TEST(testImportedLabels);
    RUN_TEST(testUploadedLabelsDifferOnlyInCase);
    RUN_TEST(testConcurrentSaves);
    RUN_TEST(testSuggestions);
    RUN_TEST(testServer);
    if (g_failures.load() == 0) std::cout << "all oi_station labels tests passed\n";
    return g_failures.load();
}
