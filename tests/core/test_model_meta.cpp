// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// model.json 读取（oi/model_meta.h）的测试。tests/data/model_meta/ 里的样例 Python 端的测试也读，
// 保证两边的解析结果一致。退出码 = 失败的检查数。
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "oi/model_meta.h"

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

const std::string kSample = std::string(OI_TEST_DATA_DIR) + "/model_meta/rf-detr-medium-coco.json";

using Fields = std::vector<std::pair<std::string, std::string>>;  // 键和原样写出的 JSON 值

// 一份合法的最小 model.json。changes 里的键替换同名的键（没有就加在 schema_version 前面），
// 值为空表示删掉这个键。每个键占一行，第一个键在第 2 行。
std::string modelJson(const Fields& changes = {}) {
    Fields fields = {{"name", "\"demo\""},
                     {"task", "\"detect\""},
                     {"architecture", "\"rf-detr-nano\""},
                     {"license", "\"Apache-2.0\""},
                     {"input_width", "384"},
                     {"input_height", "384"},
                     {"classes", "[\"scratch\", \"dent\", \"\"]"},
                     {"schema_version", "2"}};
    for (const auto& change : changes) {
        auto it = std::find_if(fields.begin(), fields.end(),
                               [&](const auto& f) { return f.first == change.first; });
        if (it == fields.end()) {
            fields.insert(fields.end() - 1, change);
        } else if (change.second.empty()) {
            fields.erase(it);
        } else {
            it->second = change.second;
        }
    }
    std::string text = "{\n";
    for (std::size_t i = 0; i < fields.size(); ++i) {
        text += "  \"" + fields[i].first + "\": " + fields[i].second +
                (i + 1 < fields.size() ? ",\n" : "\n");
    }
    return text + "}\n";
}

// 期望解析失败、错误信息含 expect，并且 *out 保持不变。
void expectInvalid(const std::string& text, const std::string& expect) {
    oi::ModelMeta meta;
    meta.name = "unchanged";
    const oi::Status st = oi::parseModelMeta(text, &meta);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    CHECK(meta.name == "unchanged");
    if (!contains(st.message(), expect)) {
        ++g_failures;
        std::cerr << "expected message containing '" << expect << "', got '" << st.message()
                  << "'\n";
    }
}

void testSample() {
    oi::ModelMeta meta;
    const oi::Status st = oi::loadModelMetaFile(kSample, &meta);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok());
    CHECK(meta.name == "rf-detr-medium-coco");
    CHECK(meta.task == "detect");
    CHECK(meta.architecture == "rf-detr-medium");
    CHECK(meta.license == "Apache-2.0");
    CHECK(contains(meta.source, "rfdetr"));
    CHECK(meta.input_width == 576 && meta.input_height == 576 && meta.input_channels == 3);
    CHECK(meta.color == "rgb" && meta.resize == "stretch");
    CHECK(meta.mean.size() == 3 && meta.mean[0] == 0.485 && meta.mean[2] == 0.406);
    CHECK(meta.stddev.size() == 3 && meta.stddev[1] == 0.224);
    // COCO 预训练模型的类别槽位就是 COCO 的类别 ID（1~90，中间有空号），槽位 0 不用。
    CHECK(meta.classes.size() == 91);
    if (meta.classes.size() == 91) {
        CHECK(meta.classes[0].empty());
        CHECK(meta.classes[1] == "person");
        CHECK(meta.classes[12].empty());
        CHECK(meta.classes[18] == "dog");
        CHECK(meta.classes[90] == "toothbrush");
    }
    CHECK(meta.max_detections == 300);
    CHECK(meta.onnx_opset == 17);
    CHECK(meta.schema_version == oi::kModelMetaSchemaVersion);
}

void testDefaults() {
    oi::ModelMeta meta;
    const oi::Status st = oi::parseModelMeta(modelJson(), &meta);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok());
    CHECK(meta.source.empty());
    CHECK(meta.input_channels == 3 && meta.color == "rgb" && meta.resize == "stretch");
    CHECK(meta.mean.size() == 3 && meta.stddev.size() == 3);
    CHECK(meta.classes.size() == 3 && meta.classes[2].empty());
    CHECK(meta.max_detections == 0 && meta.onnx_opset == 17);
    CHECK(!meta.evaluation_only);
    CHECK(oi::parseModelMeta(modelJson({{"evaluation_only", "true"}}), &meta).ok());
    CHECK(meta.evaluation_only);
    CHECK(oi::parseModelMeta(modelJson({{"evaluation_only", "false"}}), &meta).ok());
    CHECK(!meta.evaluation_only);

    // 文件开头的 BOM 允许；灰度模型。
    const std::string gray =
        "\xEF\xBB\xBF" +
        modelJson(
            {{"input_channels", "1"}, {"color", "\"gray\""}, {"mean", "[0.5]"}, {"std", "[0.25]"}});
    CHECK(oi::parseModelMeta(gray, &meta).ok());
    CHECK(meta.input_channels == 1 && meta.color == "gray" && meta.stddev[0] == 0.25);

    // 缺陷模型不需要类别名。
    const std::string anomaly =
        "{\"name\": \"a\", \"task\": \"anomaly\", \"architecture\": \"dinomaly2-l\", "
        "\"license\": \"Apache-2.0\", \"input_width\": 448, \"input_height\": 448, "
        "\"schema_version\": 2}";
    CHECK(oi::parseModelMeta(anomaly, &meta).ok());
    CHECK(meta.task == "anomaly" && meta.classes.empty());
}

// 文字检测、文字识别（任务 037）：缩放方式由任务决定，可以用 opset 11 起的 ONNX，字表的槽位 0
// 是空白。
void testText() {
    oi::ModelMeta meta;
    const Fields detect = {{"task", "\"text_detect\""},
                           {"resize", "\"keep_ratio\""},
                           {"classes", "[\"text\"]"},
                           {"onnx_opset", "11"}};
    CHECK(oi::parseModelMeta(modelJson(detect), &meta).ok());
    CHECK(meta.task == "text_detect" && meta.resize == "keep_ratio" && meta.onnx_opset == 11);

    const Fields recognize = {{"task", "\"text_recognize\""},
                              {"resize", "\"fit_height\""},
                              {"classes", "[\"\", \"A\", \"中\", \" \"]"},
                              {"onnx_opset", "11"}};
    CHECK(oi::parseModelMeta(modelJson(recognize), &meta).ok());
    CHECK(meta.classes.size() == 4 && meta.classes[2] == "中" && meta.classes[3] == " ");

    // 把 fields 里的一个键换成别的值；不给值时去掉这个键。
    const auto with = [](Fields fields, const std::string& key, const std::string& value) {
        const auto it = std::find_if(fields.begin(), fields.end(),
                                     [&](const auto& f) { return f.first == key; });
        if (value.empty()) {
            fields.erase(it);
        } else {
            it->second = value;
        }
        return modelJson(fields);
    };
    expectInvalid(with(detect, "resize", "\"stretch\""), "needs resize \"keep_ratio\"");
    expectInvalid(with(detect, "resize", "\"fit_height\""), "needs resize \"keep_ratio\"");
    expectInvalid(with(detect, "resize", ""), "needs resize \"keep_ratio\"");
    expectInvalid(with(detect, "onnx_opset", "10"), "opset must be >= 11");
    expectInvalid(with(recognize, "resize", "\"keep_ratio\""), "needs resize \"fit_height\"");
    expectInvalid(with(recognize, "classes", "[\"A\", \"B\"]"), "CTC blank");
    expectInvalid(with(recognize, "classes", "[\"\"]"), "non-empty class name");
}

// 随程序带的 PP-OCRv6 的 model.json。
void testOcrModels() {
    for (const std::string tier : {"tiny", "small", "medium"}) {
        const std::string dir = std::string(OI_OCR_META_DIR) + "/PP-OCRv6_" + tier;
        oi::ModelMeta det;
        oi::Status st = oi::loadModelMetaFile(dir + "_det/model.json", &det);
        if (!st.ok()) std::cerr << st.message() << "\n";
        CHECK(st.ok());
        CHECK(det.task == "text_detect" && det.name == "PP-OCRv6_" + tier + "_det");
        CHECK(det.color == "bgr" && det.license == "Apache-2.0");

        oi::ModelMeta rec;
        st = oi::loadModelMetaFile(dir + "_rec/model.json", &rec);
        if (!st.ok()) std::cerr << st.message() << "\n";
        CHECK(st.ok());
        CHECK(rec.task == "text_recognize" && rec.name == "PP-OCRv6_" + tier + "_rec");
        CHECK(rec.input_height == 48 && rec.color == "bgr");
        CHECK(rec.classes.size() == (tier == "tiny" ? 6906u : 18710u));
        CHECK(rec.classes.front().empty() && rec.classes.back() == " ");
    }
}

void testInvalid() {
    expectInvalid("{\"name\": \"demo\"", "line");  // JSON 语法错误带位置
    expectInvalid("[]", "must be a JSON object");
    expectInvalid(modelJson({{"schema_version", ""}}), "\"schema_version\"");
    expectInvalid(modelJson({{"schema_version", "1"}}), "unsupported schema_version 1");
    expectInvalid(modelJson({{"colour", "\"rgb\""}}), "unknown key \"colour\"");
    expectInvalid(modelJson({{"colour", "\"rgb\""}}), "line 9");  // 未知键报出所在行
    expectInvalid(modelJson({{"name", ""}}), "needs \"name\"");
    expectInvalid(modelJson({{"input_height", ""}}), "needs \"input_height\"");
    expectInvalid(modelJson({{"task", "\"track\""}}), "task must be one of");
    expectInvalid(modelJson({{"name", "\"\""}}), "name must not be empty");
    expectInvalid(modelJson({{"architecture", "\"\""}}), "architecture must not be empty");
    expectInvalid(modelJson({{"license", "\"\""}}), "license is required");
    expectInvalid(modelJson({{"input_width", "0"}}), "\"input_width\" must be an integer");
    expectInvalid(modelJson({{"input_height", "\"384\""}}), "\"input_height\" must be an integer");
    expectInvalid(modelJson({{"input_width", "384.5"}}), "\"input_width\" must be an integer");
    expectInvalid(modelJson({{"input_channels", "5"}}), "\"input_channels\" must be an integer");
    expectInvalid(modelJson({{"color", "\"gray\""}}), "needs input_channels = 1");
    expectInvalid(modelJson({{"color", "\"rgba\""}}), "color must be one of");
    expectInvalid(modelJson({{"resize", "\"letterbox\""}}), "needs resize \"stretch\"");
    expectInvalid(modelJson({{"mean", "[0.5, 0.5]"}}), "mean/std length");
    expectInvalid(modelJson({{"std", "[0.2, 0.0, 0.2]"}}), "std values must be positive");
    expectInvalid(modelJson({{"mean", "[0.5, \"a\", 0.5]"}}), "finite numbers");
    expectInvalid(modelJson({{"classes", "[\"\", \"\"]"}}), "non-empty class name");
    expectInvalid(modelJson({{"classes", ""}}), "non-empty class name");
    expectInvalid(modelJson({{"classes", "[1, 2]"}}), "must hold strings");
    expectInvalid(modelJson({{"max_detections", "-1"}}), "\"max_detections\" must be");
    expectInvalid(modelJson({{"onnx_opset", "13"}}), "opset must be >= 17");
    expectInvalid(modelJson({{"source", "5"}}), "\"source\" must be a string");
    expectInvalid(modelJson({{"evaluation_only", "1"}}),
                  "\"evaluation_only\" must be true or false");

    oi::Status st = oi::parseModelMeta(modelJson(), nullptr);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);
}

void testFiles() {
    oi::ModelMeta meta;
    std::random_device rd;
    const std::uint64_t nonce =
        (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path dir =
        fs::temp_directory_path() / fs::u8path("oi_模型元数据测试_" + std::to_string(nonce));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);

    oi::Status st = oi::loadModelMetaFile((dir / fs::u8path("不存在.json")).u8string(), &meta);
    CHECK(st.code() == oi::StatusCode::kNotFound);

    const fs::path good = dir / fs::u8path("检测模型") / "model.json";
    fs::create_directories(good.parent_path());
    std::ofstream(good, std::ios::binary) << modelJson();
    st = oi::loadModelMetaFile(good.u8string(), &meta);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok() && meta.name == "demo");

    // 文件里的错误信息带上文件路径。
    const fs::path bad = dir / "bad.json";
    std::ofstream(bad, std::ios::binary) << modelJson({{"color", "\"hsv\""}});
    st = oi::loadModelMetaFile(bad.u8string(), &meta);
    CHECK(st.code() == oi::StatusCode::kInvalidArgument);
    CHECK(contains(st.message(), "bad.json"));

    fs::remove_all(dir, ec);
}

}  // namespace

int main() {
    testSample();
    testDefaults();
    testText();
    testOcrModels();
    testInvalid();
    testFiles();
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
