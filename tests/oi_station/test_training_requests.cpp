// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 权重清单和开始训练任务的请求（docs/api/service-api.md 3.21、3.22）的测试。退出码 = 失败的检查数。
#include <cstdint>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "run_test_support.h"
#include "training_requests.h"
#include "training_weights.h"

namespace {

using namespace station_test;
using oi::StatusCode;
using oi::station::parseJobRequest;

void testWeights() {
    std::set<std::string> ids, files, variants;
    for (const auto& a : oi::station::weightAssets()) {
        ids.insert(a.id);
        files.insert(a.file);
        CHECK(a.digest.size() == (a.algorithm == "sha256" ? 64u : 32u) &&
              a.digest.find_first_not_of("0123456789abcdef") == std::string::npos);
        CHECK(a.url.compare(0, 8, "https://") == 0);
        // 只有 SAM 3 不是 Apache-2.0，要自己申请，只能用来标注。
        const bool own_license = a.license != "Apache-2.0";
        CHECK(own_license == (a.id == "sam3") && own_license == !a.license_url.empty());
        // 能用来训练的都能交付，官方权重都只能测试。
        CHECK(a.evaluation_only == (a.use == "convert"));
        if (a.use == "convert") variants.insert(a.variant);
    }
    CHECK(ids.size() == oi::station::weightAssets().size() && files.size() == ids.size());
    CHECK(variants.size() ==
          oi::station::convertDetectVariants().size() + oi::station::segmentVariants().size());
    CHECK(oi::station::findWeightAsset("nope") == nullptr);
    const auto* dfine_nano = oi::station::findWeightAsset("d-fine-nano-coco");
    CHECK(dfine_nano != nullptr && dfine_nano->use == "init" &&
          dfine_nano->tasks == std::vector<std::string>{"detect"} &&
          dfine_nano->variant == "d-fine-nano" && dfine_nano->license == "Apache-2.0" &&
          !dfine_nano->evaluation_only && dfine_nano->file == "d-fine-nano-coco.safetensors" &&
          dfine_nano->page == "https://huggingface.co/ustc-community/dfine-nano-coco" &&
          dfine_nano->url ==
              "https://huggingface.co/ustc-community/dfine-nano-coco/resolve/"
              "066438d3d8f0da137a37b38fdf3368fd4afceced/model.safetensors" &&
          dfine_nano->size_bytes == 15278996u && dfine_nano->algorithm == "sha256" &&
          dfine_nano->digest == "19e06bdc873da819920a8d373b879721a5b9759d822f8213220bb09abbdab58b");
    const auto* dfine_small = oi::station::findWeightAsset("d-fine-small-coco");
    CHECK(dfine_small != nullptr && dfine_small->use == "init" &&
          dfine_small->tasks == std::vector<std::string>{"detect"} &&
          dfine_small->variant == "d-fine-small" && dfine_small->license == "Apache-2.0" &&
          !dfine_small->evaluation_only && dfine_small->file == "d-fine-small-coco.safetensors" &&
          dfine_small->page == "https://huggingface.co/ustc-community/dfine-small-coco" &&
          dfine_small->url ==
              "https://huggingface.co/ustc-community/dfine-small-coco/resolve/"
              "f79e65b5fbb33ceb9d3ebba042955d7410c608f8/model.safetensors" &&
          dfine_small->size_bytes == 41497620u && dfine_small->algorithm == "sha256" &&
          dfine_small->digest ==
              "a144baff3a27bfd538fe37b11fa8d4fca5744b8c054b5301e7c699a1379cd18f");
    CHECK(oi::station::modelArchitecture("detect", "nano") == "rf-detr-nano");
    CHECK(oi::station::modelArchitecture("detect", "d-fine-nano") == "d-fine-nano");
    CHECK(oi::station::modelArchitecture("detect", "d-fine-small") == "d-fine-small");
    CHECK(oi::station::modelArchitecture("segment", "seg-nano") == "rf-detr-seg-nano");
    CHECK(oi::station::modelArchitecture("anomaly", "small") == "dinomaly-small");
    CHECK(oi::station::modelArchitecture("anomaly", "patchcore-small") == "patchcore-small");
    for (const auto& variant : oi::station::anomalyVariants()) {
        const auto& a = oi::station::anomalyWeights(variant);
        const std::string expected_variant = variant == "patchcore-small" ? "small" : variant;
        CHECK(a.use == "init" && a.variant == expected_variant &&
              a.tasks == std::vector<std::string>{"anomaly"} && a.size_bytes > 0);
    }
    CHECK(oi::station::anomalyWeights("patchcore-small").id == "dinov2-reg-small");
}

void testRequests() {
    Json out;
    std::string reason;
    const auto ok = [&](const Json& body) { return parseJobRequest(body, &out, &reason).ok(); };
    const auto bad = [&](const Json& body, const std::string& why = "") {
        return parseJobRequest(body, &out, &reason).code() == StatusCode::kInvalidArgument &&
               reason == why;
    };
    CHECK(bad(Json()) && bad(Json::object()) && bad({{"kind", "install"}}) && bad({{"kind", 1}}));
    CHECK(ok({{"kind", "check_dataset"}, {"dataset", "零件A"}, {"other", 1}}));
    CHECK(out == Json({{"kind", "check_dataset"}, {"dataset", "零件A"}}));
    CHECK(bad({{"kind", "check_dataset"}}) && bad({{"kind", "check_dataset"}, {"dataset", ""}}));

    Json fetch = {{"kind", "fetch_weights"}, {"weights", "dinov2-small"}};
    CHECK(ok(fetch) && out["accept_evaluation_only"] == false && !out.contains("upload"));
    fetch["weights"] = "rf-detr-nano-coco";
    CHECK(bad(fetch, "evaluation_only"));
    fetch["accept_evaluation_only"] = true;
    CHECK(ok(fetch));
    fetch["accept_evaluation_only"] = "true";
    CHECK(bad(fetch));
    CHECK(bad({{"kind", "fetch_weights"}, {"weights", "nope"}}));

    // SAM 3：不能下载，导入前要同意许可证，记在任务里。
    fetch = {{"kind", "fetch_weights"}, {"weights", "sam3"}, {"accept_license", true}};
    CHECK(bad(fetch, "gated"));
    fetch["upload"] = "4be27a9058c1f05d";
    CHECK(ok(fetch) && out["accept_license"] == true);
    fetch["accept_license"] = false;
    CHECK(bad(fetch, "license_not_accepted"));
    fetch.erase("accept_license");
    CHECK(bad(fetch, "license_not_accepted"));
    fetch["accept_license"] = 1;
    CHECK(bad(fetch));
    CHECK(ok({{"kind", "fetch_weights"}, {"weights", "sam2.1-tiny"}}) &&
          !out.contains("accept_license"));

    // 自动标：每个类别一个英文词。
    const auto prompt = [](const Json& id, const Json& text) {
        return Json{{"class_id", id}, {"text", text}};
    };
    Json label = {{"kind", "prelabel"}, {"dataset", "零件A"}};
    CHECK(bad(label));
    label["prompts"] = std::vector<Json>{prompt(1, "screw hole"), prompt(2, "scratch")};
    CHECK(ok(label) && out["threshold"] == 0.5 && out["prompts"] == label["prompts"]);
    label["threshold"] = 1.5;
    CHECK(bad(label));
    label["threshold"] = 0.3;
    CHECK(ok(label) && out["threshold"] == 0.3);
    for (const Json& wrong : {prompt(1, "划痕"), prompt(1, " "), prompt("1", "hole"),
                              prompt(1, std::string(101, 'a')), Json("hole")}) {
        label["prompts"] = std::vector<Json>{wrong};
        CHECK(bad(label));
    }
    label["prompts"] = std::vector<Json>(21, prompt(1, "hole"));
    CHECK(bad(label));

    Json convert = {
        {"kind", "convert"}, {"model", "a"}, {"variant", "nano"}, {"weights", "rf-detr-nano-coco"}};
    CHECK(bad(convert, "evaluation_only"));
    convert["accept_evaluation_only"] = true;
    CHECK(ok(convert));
    Json changed = convert;
    changed["variant"] = "small";
    CHECK(bad(changed));
    changed = convert;
    changed["weights"] = "dinov2-small";
    CHECK(bad(changed));
    changed = convert;
    changed["upload"] = "1";
    CHECK(bad(changed));
    changed = convert;
    changed["model"] = "a/b";
    CHECK(bad(changed, "bad_name"));
    changed = {{"kind", "convert"}, {"model", "a"}, {"variant", "seg-nano"}, {"upload", "1"}};
    CHECK(bad(changed));  // 自己的检查点要写许可证和来源
    changed["license"] = "Apache-2.0";
    changed["source"] = "旧电脑";
    CHECK(ok(changed) && !out.contains("weights") && out["source"] == "旧电脑");

    const Json train = {{"kind", "train"},    {"model", "a"},
                        {"task", "detect"},   {"variant", "nano"},
                        {"dataset", "零件A"}, {"init", {{"weights", "dinov2-small"}}}};
    CHECK(ok(train));
    CHECK(out["options"] == Json({{"epochs", 100},
                                  {"batch_size", 8},
                                  {"lr", 0.0001},
                                  {"flip", true},
                                  {"val_ratio", 0.2},
                                  {"val_dataset", nullptr},
                                  {"seed", 0},
                                  {"device", "auto"}}));
    const auto with = [&](const char* key, const Json& value) {
        Json j = train;
        j[key] = value;
        return j;
    };
    CHECK(bad(with("task", "other")) && bad(with("variant", "seg-nano")) &&
          bad(with("variant", "xlarge")) && bad(with("init", nullptr)) &&
          bad(with("init", {{"weights", "rf-detr-nano-coco"}})) &&
          bad(with("init", {{"weights", "d-fine-nano-coco"}})) &&
          bad(with("init", {{"weights", "d-fine-small-coco"}})) &&
          bad(with("init", {{"weights", "dinov2-small"}, {"model", "b"}})) &&
          bad(with("license", 1)) && bad(with("source", std::string(501, 'x'))) &&
          bad(with("options", 1)));
    CHECK(ok(with("init", {{"model", "b"}})));
    // D-FINE：只能训练、不能转换；初始权重必须与尺寸匹配，两个方向配错都返回 400。
    Json dfine = {{"kind", "train"},    {"model", "a"},
                  {"task", "detect"},   {"variant", "d-fine-nano"},
                  {"dataset", "零件A"}, {"init", {{"weights", "d-fine-nano-coco"}}}};
    CHECK(ok(dfine));
    dfine["variant"] = "d-fine-small";
    CHECK(bad(dfine));
    dfine["init"] = {{"weights", "d-fine-small-coco"}};
    CHECK(ok(dfine));
    dfine["init"] = {{"weights", "dinov2-small"}};
    CHECK(bad(dfine));
    dfine["variant"] = "d-fine-nano";
    dfine["init"] = {{"weights", "dinov2-small"}};
    CHECK(bad(dfine));
    dfine["init"] = {{"weights", "d-fine-small-coco"}};
    CHECK(bad(dfine));
    dfine["init"] = {{"model", "b"}};
    CHECK(ok(dfine));
    CHECK(bad({{"kind", "train"},
               {"model", "a"},
               {"task", "segment"},
               {"variant", "seg-nano"},
               {"dataset", "零件A"},
               {"init", {{"weights", "d-fine-nano-coco"}}}}));
    CHECK(bad({{"kind", "convert"},
               {"model", "a"},
               {"variant", "d-fine-nano"},
               {"upload", "1"},
               {"license", "Apache-2.0"},
               {"source", "旧电脑"}}));
    CHECK(bad({{"kind", "convert"},
               {"model", "a"},
               {"variant", "d-fine-small"},
               {"weights", "d-fine-small-coco"}}));
    for (const Json& options : std::vector<Json>{{{"epochs", 1}, {"batch_size", 256}},
                                                 {{"lr", 0.5}, {"val_ratio", 0.99}},
                                                 {{"flip", false}, {"val_dataset", "b"}},
                                                 {{"device", "cuda"}, {"seed", 7}}}) {
        CHECK(ok(with("options", options)));
        for (const auto& item : options.items()) CHECK(out["options"][item.key()] == item.value());
    }
    for (const Json& options : std::vector<Json>{{{"epochs", 0}},
                                                 {{"epochs", 10001}},
                                                 {{"epochs", 1.5}},
                                                 {{"epochs", UINT64_MAX}},
                                                 {{"epochs", "1"}},
                                                 {{"batch_size", 257}},
                                                 {{"lr", 0}},
                                                 {{"lr", 1}},
                                                 {{"val_ratio", 1.0}},
                                                 {{"flip", 1}},
                                                 {{"val_dataset", 1}},
                                                 {{"device", "tpu"}},
                                                 {{"seed", -1}},
                                                 {{"max_steps", 5}},
                                                 {{"command", "x"}}}) {
        CHECK(bad(with("options", options)));
    }
    Json anomaly = {{"kind", "train"},
                    {"model", "a"},
                    {"task", "anomaly"},
                    {"variant", "small"},
                    {"dataset", "b"}};
    CHECK(ok(anomaly) && !out.contains("init") &&
          out["options"] == Json({{"max_steps", 5000},
                                  {"size", 392},
                                  {"batch_size", 8},
                                  {"val_ratio", 0.2},
                                  {"seed", 0},
                                  {"device", "auto"}}));
    anomaly["options"] = {{"size", 400}};
    CHECK(bad(anomaly));
    anomaly["options"] = {{"epochs", 5}};
    CHECK(bad(anomaly));
    anomaly["options"] = {{"size", 448}};
    CHECK(ok(anomaly));
    anomaly["init"] = {{"weights", "dinov2-small"}};
    CHECK(bad(anomaly));

    // 良品比对：只有 4 个默认选项；不支持 max_steps、val_ratio、init 和 convert。
    Json patchcore = {{"kind", "train"},
                      {"model", "a"},
                      {"task", "anomaly"},
                      {"variant", "patchcore-small"},
                      {"dataset", "b"}};
    CHECK(ok(patchcore) && !out.contains("init") &&
          out["options"] ==
              Json({{"size", 392}, {"batch_size", 8}, {"seed", 0}, {"device", "auto"}}));
    patchcore["options"] = {{"size", 448}, {"batch_size", 4}, {"seed", 3}, {"device", "cpu"}};
    CHECK(ok(patchcore) && out["options"] == patchcore["options"]);
    for (const Json& bad_opt : std::vector<Json>{{{"max_steps", 100}}, {{"val_ratio", 0.2}}}) {
        patchcore["options"] = bad_opt;
        const oi::Status st = parseJobRequest(patchcore, &out, &reason);
        CHECK(st.code() == StatusCode::kInvalidArgument && reason.empty() &&
              st.message().find("patchcore-small") != std::string::npos);
    }
    patchcore.erase("options");
    patchcore["init"] = {{"weights", "dinov2-reg-small"}};
    CHECK(bad(patchcore));
    CHECK(bad({{"kind", "convert"},
               {"model", "a"},
               {"variant", "patchcore-small"},
               {"upload", "1"},
               {"license", "Apache-2.0"},
               {"source", "旧电脑"}}));
}

void testAssistantRequests() {
    Json out;
    const auto ask = [&](const std::string& method, Json fields) {
        fields["dataset"] = "零件A";
        fields["image"] = "images/1.jpg";
        return oi::station::parseAssistantRequest(method, fields, &out).ok();
    };
    const Json point = {860, 655.5, 1};
    const Json box = {812.5, 640, 96, 41.5};

    CHECK(ask("prepare", Json::object()));
    CHECK(out == Json({{"method", "prepare"},
                       {"dataset", "零件A"},
                       {"image", "images/1.jpg"},
                       {"region", nullptr}}));
    CHECK(ask("prepare", {{"region", box}}) && out["region"] == box);
    CHECK(!ask("prepare", {{"region", {0, 0, 0, 10}}}) && !ask("prepare", {{"region", "all"}}));
    CHECK(!oi::station::parseAssistantRequest("prepare", Json(), &out).ok() &&
          !oi::station::parseAssistantRequest("prepare", {{"dataset", "a"}}, &out).ok());

    CHECK(ask("segment", {{"points", Json::array({point, {1, 2, 0}})}}) &&
          out["points"].size() == 2 && out["box"].is_null());
    CHECK(ask("segment", {{"box", box}}) && out["box"] == box && out["points"].empty());
    // 至少要有一个目标上的点，或者一个框。
    CHECK(!ask("segment", Json::object()) &&
          !ask("segment", {{"points", Json::array({{1, 2, 0}})}}));
    CHECK(!ask("segment", {{"points", Json::array({{1, 2, 3}})}}) &&
          !ask("segment", {{"points", Json::array({{1, 2}})}}) &&
          !ask("segment", {{"points", {1, 2, 1}}}) && !ask("segment", {{"box", {1, 2, 3}}}));
    CHECK(ask("segment", {{"points", Json(50, point)}}) &&
          !ask("segment", {{"points", Json(51, point)}}));

    CHECK(ask("find", {{"boxes", Json::array({box})}}) && out["threshold"] == 0.5 &&
          out["text"].is_null() && out["exclude"].empty());
    CHECK(ask("find", {{"text", "screw"}, {"threshold", 0.3}}) && out["text"] == "screw" &&
          out["threshold"] == 0.3);
    CHECK(!ask("find", {{"exclude", Json::array({box})}}) &&
          !ask("find", {{"text", "screw"}, {"threshold", 1.5}}) &&
          !ask("find", {{"boxes", Json::array({{0, 0, -1, 5}})}}));
    CHECK(ask("find", {{"boxes", Json(12, box)}, {"exclude", Json(8, box)}}) &&
          !ask("find", {{"boxes", Json(12, box)}, {"exclude", Json(9, box)}}));
}

}  // namespace

int main() {
    testAssistantRequests();
    testWeights();
    testRequests();
    if (g_failures.load() == 0) std::cout << "all training request tests passed\n";
    return g_failures.load();
}
