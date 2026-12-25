// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 用真的 Python 跑脚本（任务 045）：放进流程里跑，每种类型的值来回一致，脚本出错时说清楚是第几行。
// 退出码 = 失败的检查数。加参数 bench 时测来回一次要多久。
#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "oi/flow.h"
#include "oi/registry.h"
#include "packages.h"
#include "python_library.h"
#include "value_json.h"

namespace {

namespace fs = std::filesystem;
namespace py = oi::python;
using oi::StatusCode;

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

fs::path g_dir;

void writeScript(const std::string& name, const std::string& source) {
    fs::create_directories(g_dir);
    std::ofstream(g_dir / (name + ".py"), std::ios::binary) << source;
}

// 每种类型的端口都有一个，原样返回；图反色。
const char kEverything[] = R"(import openinspect as oi

TYPES = [oi.Image, oi.Region, oi.Pose2D, oi.AnomalyResult, list[oi.Pose2D], list[oi.Detection],
         list[oi.Measurement], list[oi.Line2D], list[oi.Circle2D], bool, int, float, str]

class Everything(oi.Operator):
    label = "全都有"
    summary = "Returns its inputs"
    version = "2.1.0"
    inputs = [oi.Port(f"p{i}", t, "口") for i, t in enumerate(TYPES)]
    outputs = inputs

    def run(self, p0, **others):
        return {"p0": 255 - p0, **others}
)";

// 平均亮度，按参数出各种错。
const char kBrightness[] = R"(import numpy as np
import openinspect as oi

class Brightness(oi.Operator):
    inputs = [oi.Port("image", oi.Image, "图像")]
    outputs = [oi.Port("result", list[oi.Measurement])]
    params = [
        oi.Param("limit", 100.0, "上限", min=0, max=255, unit="级"),
        oi.Param("how", "ok", choices=["ok", ("raise", "报错"), "loop", "abort"]),
        oi.Param("bad_init", False, needs_stop=True),
        oi.Param("times", 1, min=1, max=9, advanced=True),
    ]

    def init(self):
        print("初始化")
        if self.bad_init:
            raise RuntimeError("no model")

    def run(self, image):
        if self.how == "raise" and image[0, 0] == 13:
            raise ValueError("看不清")
        while self.how == "loop" and image[0, 0] == 13:
            pass
        if self.how == "abort" and image[0, 0] == 13:
            import os
            os.abort()
        mean = float(np.mean(image)) * self.times
        return [oi.Measurement("亮度", mean, upper=self.limit)]
)";

const char kFlow[] = R"({
  "format": "openinspect.flow", "version": 1, "name": "t",
  "inputs": [{"name": "image", "type": "Image"}],
  "nodes": [{"id": "b", "op": "python.brightness", "inputs": {"image": "input.image"},
             "params": {@}}],
  "outputs": ["b.result"]
})";

std::unique_ptr<oi::Flow> loadFlow(const oi::Registry& registry, const std::string& params,
                                   oi::Status* st) {
    std::string text = kFlow;
    text.replace(text.find('@'), 1, params);
    std::unique_ptr<oi::Flow> flow;
    *st = oi::Flow::fromJson(text, registry, &flow, g_dir.u8string());
    return flow;
}

oi::Image image(std::uint8_t value) {
    oi::Image img = oi::Image::allocate(64, 48, 1, oi::PixelDepth::kU8);
    std::memset(img.data.get(), value, 64 * 48);
    return img;
}

// 跑一件，返回亮度；出错时返回 -1，原因在 *st。
double runFlow(oi::Flow* flow, std::uint8_t value, oi::Status* st) {
    oi::Context ctx;
    ctx.set("input.image", image(value));
    *st = flow->run(ctx);
    const auto* result = ctx.get<std::vector<oi::Measurement>>("b.result");
    return st->ok() && result != nullptr && result->size() == 1 ? (*result)[0].value : -1.0;
}

void testFlow(const oi::Registry& registry) {
    oi::Status st;
    auto flow = loadFlow(registry, R"("limit": 50, "times": 2)", &st);
    CHECK(st.ok());
    if (!flow) {
        std::cerr << st.message() << "\n";
        return;
    }
    oi::Context ctx;
    ctx.set("input.image", image(30));
    CHECK(flow->run(ctx).ok());
    const auto* result = ctx.get<std::vector<oi::Measurement>>("b.result");
    CHECK(result != nullptr && result->size() == 1);
    if (result != nullptr && result->size() == 1) {
        CHECK((*result)[0].name == "亮度" && (*result)[0].value == 60.0);
        CHECK((*result)[0].upper == 50.0 && (*result)[0].verdict == oi::Verdict::kFail);
    }

    loadFlow(registry, R"("bad_init": true)", &st);
    CHECK(st.message().find("line 17: RuntimeError: no model") != std::string::npos);
    loadFlow(registry, R"("limit": 300)", &st);
    CHECK(st.code() == StatusCode::kInvalidArgument);
}

void testErrors(const oi::Registry& registry) {
    oi::Status st;
    auto flow = loadFlow(registry, R"("how": "raise")", &st);
    CHECK(runFlow(flow.get(), 13, &st) < 0);
    CHECK(st.message().find("line 21: ValueError: 看不清") != std::string::npos);
    CHECK(runFlow(flow.get(), 20, &st) == 20.0);

    flow = loadFlow(registry, R"("how": "loop")", &st);
    CHECK(runFlow(flow.get(), 13, &st) < 0);
    CHECK(st.code() == StatusCode::kDeadlineExceeded);
    const bool says_line =
        st.message().find("line 22: run() took longer than 2000 ms") != std::string::npos ||
        st.message().find("line 23: run() took longer than 2000 ms") != std::string::npos;
    CHECK(says_line);
    if (!says_line) std::cerr << st.message() << "\n";
    CHECK(runFlow(flow.get(), 20, &st) == 20.0);

    flow = loadFlow(registry, R"("how": "abort", "timeout_ms": 5000)", &st);
    CHECK(runFlow(flow.get(), 13, &st) < 0);
    CHECK(st.message().find("see the log of python.brightness") != std::string::npos);
    CHECK(runFlow(flow.get(), 20, &st) == 20.0);
}

void testEverything(const oi::Registry& registry) {
    auto op = registry.create("python.everything");
    CHECK(op != nullptr);
    if (!op) return;
    const oi::OperatorInfo info = op->info();
    CHECK(info.label == "全都有" && info.version == "2.1.0" && info.inputs.size() == 13);
    CHECK(info.license == "LicenseRef-User-Script" && !info.side_effects);
    CHECK(op->init({}).ok());

    oi::Image color = oi::Image::allocate(5, 4, 3, oi::PixelDepth::kU8);
    for (int i = 0; i < 60; ++i) color.data[i] = static_cast<std::uint8_t>(i);
    color.calibration_id = "calib";
    oi::Region region;
    region.kind = oi::Region::Kind::kMask;
    region.mask = image(255);
    oi::Pose2D pose;
    pose.x_px = 1.0 / 3;
    pose.x_mm = 5;
    pose.has_physical = true;
    oi::Detection detection;
    detection.class_id = 1;
    detection.class_name = "孔";
    detection.confidence = 0.7f;
    detection.box.kind = oi::Region::Kind::kPolygon;
    detection.box.polygon = {{0, 0}, {4, 0}, {4, 4}};
    detection.mask = image(255);
    detection.contours = {{{1.5, 2}, {3, 4}}};
    detection.text = "x\xff";  // 不是 UTF-8
    oi::AnomalyResult anomaly;
    anomaly.score = 0.125f;
    anomaly.heatmap = oi::Image::allocate(3, 2, 1, oi::PixelDepth::kF32);
    oi::Line2D line;
    line.p2_px = {9, 8};
    oi::Circle2D circle;
    circle.radius_px = 2.5;
    const std::vector<oi::Value> values = {
        color,
        region,
        pose,
        anomaly,
        std::vector<oi::Pose2D>{pose, {}},
        std::vector<oi::Detection>{detection, {}},
        std::vector<oi::Measurement>{{"宽", 2, "mm", 1, 3, oi::Verdict::kPass}},
        std::vector<oi::Line2D>{line},
        std::vector<oi::Circle2D>{circle},
        true,
        std::int64_t{-7},
        0.1,
        std::string("多行\n文字")};
    oi::Context ctx;
    std::vector<std::string> in;
    std::vector<std::string> out;
    for (std::size_t i = 0; i < values.size(); ++i) {
        in.push_back("in.p" + std::to_string(i));
        out.push_back("out.p" + std::to_string(i));
        ctx.set(in.back(), values[i]);
    }
    const oi::Status st = op->run(ctx, in, out);
    CHECK(st.ok());
    if (!st.ok()) {
        std::cerr << st.message() << "\n";
        return;
    }
    const auto* inverted = ctx.get<oi::Image>("out.p0");
    CHECK(inverted != nullptr && inverted->channels == 3 && inverted->data[59] == 255 - 59);
    CHECK(inverted != nullptr && inverted->calibration_id == "calib");
    // 坏字节换成了 U+FFFD，别的都一样。
    std::vector<oi::Value> expected = values;
    detection.text = "x\xef\xbf\xbd";
    expected[5] = std::vector<oi::Detection>{detection, {}};
    for (std::size_t i = 1; i < values.size(); ++i) {
        py::ImageWriter a;
        py::ImageWriter b;
        const py::Json left = py::encodeValue(expected[i], &a);
        const py::Json right = py::encodeValue(*ctx.find(out[i]), &b);
        CHECK(left == right);
        if (left != right) std::cerr << left << "\n" << right << "\n";
    }
}

void testBadScripts(const py::Runtime& runtime) {
    py::ScriptReader reader(runtime, g_dir.u8string());
    std::shared_ptr<const py::Script> script;
    py::ScriptProblem problem;
    CHECK(!reader.read("a", "import openinspect as oi\nx = (\n", &script, &problem).ok());
    CHECK(problem.line == 2 && problem.message.find("SyntaxError") == 0);
    CHECK(problem.traceback.find("a.py") != std::string::npos);
    CHECK(!reader.read("a", "import os\nos._exit(4)\n", &script, &problem).ok());
    CHECK(problem.message.find("exit code 4") != std::string::npos);
    // GBK 写的“亮度”。
    CHECK(!reader.read("a", "label = '\xc1\xc1\xb6\xc8'\n", &script, &problem).ok());
    CHECK(problem.message.find("not UTF-8") != std::string::npos);
    CHECK(reader.read("everything", kEverything, &script, &problem).ok());
    py::Versions versions;
    CHECK(reader.versions(&versions).ok());
    CHECK(versions.python.rfind("3.", 0) == 0 && !versions.numpy.empty());
}

// 真的装一个包，.whl 由脚本现做。解释器没带 pip 时不测。
void testPackages(py::Runtime runtime) {
    const std::string make_wheel =
        "import pip, zipfile\n"
        "with zipfile.ZipFile('extra.whl', 'w') as z:\n"
        "    z.writestr('my_extra.py', 'VALUE = 5\\n')\n"
        "    z.writestr('my_extra-1.2.dist-info/METADATA',\n"
        "               'Metadata-Version: 2.1\\nName: My-Extra\\nVersion: 1.2\\n')\n"
        "    z.writestr('my_extra-1.2.dist-info/WHEEL', 'Tag: py3-none-any\\n')\n"
        "import openinspect as oi\n"
        "class A(oi.Operator): pass\n";
    const std::string use_it =
        "import my_extra, openinspect as oi\n"
        "class A(oi.Operator):\n"
        "    label = f'{my_extra.VALUE}'\n"
        "    outputs = [oi.Port('value', int)]\n"
        "    def run(self): return 1\n";
    std::shared_ptr<const py::Script> script;
    py::ScriptProblem problem;
    {
        py::ScriptReader reader(runtime, g_dir.u8string());
        reader.read("make", make_wheel, &script, &problem);
        if (problem.message.find("No module named 'pip'") != std::string::npos) {
            std::cout << "no pip, not installing packages\n";
            return;
        }
        CHECK(!reader.read("use", use_it, &script, &problem).ok());
        CHECK(problem.message.find("No module named 'my_extra'") != std::string::npos);
    }

    py::PackageStore store(g_dir.u8string());
    store.load();
    py::PackageProblem refused;
    bool changed = false;
    const std::string path = (g_dir / ".work" / "_read" / "extra.whl").u8string();
    const oi::Status st = store.change(runtime, {{path, "my_extra-1.2-py3-none-any (1).whl"}}, "",
                                       &refused, &changed);
    CHECK(st.ok() && changed);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(store.list().size() == 1 && store.list()[0].name == "My-Extra" &&
          store.list()[0].version == "1.2" && store.list()[0].sha256.size() == 64 &&
          store.list()[0].file == "my_extra-1.2-py3-none-any.whl");
    runtime.packages = store.dir();
    {
        py::ScriptReader reader(runtime, g_dir.u8string());
        CHECK(reader.read("use", use_it, &script, &problem).ok());
        CHECK(script && script->info.label == "5");
    }
    CHECK(store.change(runtime, {}, "numpy", &refused, &changed).code() ==
          oi::StatusCode::kInvalidArgument);
    CHECK(refused.reason == "bad_package" && !changed);
    CHECK(store.change(runtime, {}, "my_extra", &refused, &changed).ok() && changed);
    CHECK(store.list().empty());
}

void bench(const oi::Registry& registry) {
    struct Case {
        int width, height, channels;
    };
    for (const Case c : {Case{1280, 1024, 1}, {2448, 2048, 1}, {2448, 2048, 3}, {5472, 3648, 1}}) {
        auto op = registry.create("python.first_pixel");
        CHECK(op && op->init({}).ok());
        oi::Context ctx;
        ctx.set("in", oi::Image::allocate(c.width, c.height, c.channels, oi::PixelDepth::kU8));
        std::vector<double> ms;
        for (int i = 0; i < 1000; ++i) {
            const auto start = std::chrono::steady_clock::now();
            CHECK(op->run(ctx, {"in"}, {"out"}).ok());
            const std::chrono::duration<double, std::milli> took =
                std::chrono::steady_clock::now() - start;
            ms.push_back(took.count());
        }
        std::sort(ms.begin(), ms.end());
        std::cout << c.width << "x" << c.height << "x" << c.channels << "  p50 " << ms[500]
                  << " ms  p99 " << ms[990] << " ms\n";
    }
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 10; ++i) CHECK(registry.create("python.first_pixel")->init({}).ok());
    const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - start;
    std::cout << "start and stop  " << took.count() / 10 << " ms\n";
}

}  // namespace

int main(int argc, char** argv) {
    g_dir = fs::temp_directory_path() / fs::u8path("oi_python_scripts_tests_中文");
    std::error_code ec;
    fs::remove_all(g_dir, ec);

    py::Runtime runtime;
    const oi::Status found = py::findRuntime(OI_TEST_PYTHON_HOME, OI_TEST_PYTHON, &runtime);
    CHECK(found.ok());
    if (!found.ok()) {
        std::cerr << found.message() << "\n";
        return g_failures;
    }
    writeScript("everything", kEverything);
    writeScript("brightness", kBrightness);
    writeScript("first_pixel",
                "import openinspect as oi\n"
                "class First(oi.Operator):\n"
                "    inputs = [oi.Port('image', oi.Image)]\n"
                "    outputs = [oi.Port('value', int)]\n"
                "    def run(self, image): return image.flat[0]\n");
    oi::Registry registry;
    {
        std::vector<py::ReadScript> scripts;
        py::ScriptReader reader(runtime, g_dir.u8string());
        CHECK(py::registerScripts(&reader, &registry, &scripts).ok());
        CHECK(scripts.size() == 3);
        for (const py::ReadScript& s : scripts) {
            CHECK(s.script != nullptr);
            if (!s.script) std::cerr << s.name << ": " << s.problem.traceback << "\n";
        }
    }

    if (argc > 1 && std::string(argv[1]) == "bench") {
        bench(registry);
        return g_failures;
    }
    testFlow(registry);
    testErrors(registry);
    testEverything(registry);
    testBadScripts(runtime);
    testPackages(runtime);

    fs::remove_all(g_dir, ec);
    if (g_failures == 0) std::cout << "all passed\n";
    return g_failures;
}
