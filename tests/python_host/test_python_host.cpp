// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Python 算子 C++ 这一头的测试（任务 045）：值的转换、共享内存、算子的起停和出错。
// 用假的 Python（fake_python.cpp），真的 Python 见 test_python_scripts.cpp。退出码 = 失败的检查数。
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "oi/registry.h"
#include "packages.h"
#include "python_library.h"
#include "shared_block.h"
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

std::string readFile(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void writeFile(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

oi::Image grayImage(int width, int height, std::uint8_t value) {
    oi::Image image = oi::Image::allocate(width, height, 1, oi::PixelDepth::kU8);
    std::memset(image.data.get(), value, image.stride * static_cast<std::size_t>(height));
    return image;
}

// ---------------------------------------------------------------------------

std::string roundTrip(const std::string& type, const oi::Value& value) {
    py::ImageWriter images;
    const py::Json json = py::encodeValue(value, &images);
    std::vector<std::uint8_t> memory(images.size());
    images.write(memory.data());
    oi::Value back;
    const oi::Status st = py::decodeValue(type, json, memory.data(), memory.size(), &back);
    if (!st.ok()) return st.message();
    // 再转一次，应该和第一次一模一样。
    py::ImageWriter again;
    if (py::encodeValue(back, &again) != json) return "different: " + json.dump();
    std::vector<std::uint8_t> memory2(again.size());
    again.write(memory2.data());
    if (memory2 != memory) return "different pixels";
    return back.index() == value.index() ? "" : "different type";
}

void testValues() {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    oi::Region polygon;
    polygon.kind = oi::Region::Kind::kPolygon;
    polygon.polygon = {{1, 2}, {3.5, -4}, {nan, inf}};
    oi::Region mask;
    mask.kind = oi::Region::Kind::kMask;
    mask.mask = grayImage(3, 2, 255);
    oi::Detection detection;
    detection.class_id = 3;
    detection.class_name = "划痕";
    detection.confidence = 0.25f;
    detection.box = polygon;
    detection.mask = grayImage(5, 4, 7);
    detection.mask_x = -1;
    detection.mask_y = 9;
    detection.contours = {{{0, 0}, {1, 1}}, {}};
    detection.text = "A\nB";
    oi::Measurement measurement{"宽", 1.25, "mm", -inf, 2.0, oi::Verdict::kFail};
    oi::Pose2D pose;
    pose.x_px = 0.1;
    pose.angle_deg = nan;
    pose.has_physical = true;
    oi::Line2D line;
    line.p2_px = {3, 4};
    oi::Circle2D circle;
    circle.radius_mm = 5;

    CHECK(roundTrip("bool", true).empty());
    CHECK(roundTrip("std::int64_t", std::int64_t{1} << 62).empty());
    CHECK(roundTrip("double", 0.1).empty());
    CHECK(roundTrip("double", -inf).empty());
    CHECK(roundTrip("std::string", std::string("中文\0x", 8)).empty());
    CHECK(roundTrip("Image", grayImage(7, 3, 9)).empty());
    CHECK(roundTrip("Region", polygon).empty());
    CHECK(roundTrip("Region", mask).empty());
    CHECK(roundTrip("Pose2D", pose).empty());
    CHECK(roundTrip("AnomalyResult", oi::AnomalyResult{0.5f, grayImage(2, 2, 1)}).empty());
    CHECK(roundTrip("std::vector<Pose2D>", std::vector<oi::Pose2D>{pose, pose}).empty());
    CHECK(roundTrip("std::vector<Detection>", std::vector<oi::Detection>{detection, {}}).empty());
    CHECK(roundTrip("std::vector<Measurement>", std::vector<oi::Measurement>{measurement}).empty());
    CHECK(roundTrip("std::vector<Line2D>", std::vector<oi::Line2D>{line}).empty());
    CHECK(roundTrip("std::vector<Circle2D>", std::vector<oi::Circle2D>{circle}).empty());

    // 每行后面有空隙的图，送过去时去掉。
    oi::Image padded = oi::Image::allocate(4, 3, 1, oi::PixelDepth::kU8);
    for (int i = 0; i < 12; ++i) padded.data[i] = static_cast<std::uint8_t>(i);
    padded.width = 2;
    py::ImageWriter images;
    const py::Json json = py::encodeValue(padded, &images);
    CHECK(images.size() == 6);
    std::uint8_t memory[6];
    images.write(memory);
    const std::uint8_t expected[6] = {0, 1, 4, 5, 8, 9};
    CHECK(std::memcmp(memory, expected, 6) == 0);
    CHECK(py::encodeValue(oi::Image{}, &images).is_null());

    // 对方乱写的，都要挡住，不能读到外面去。
    const auto decode = [&](py::Json j) {
        oi::Value out;
        return py::decodeValue("Image", j, memory, sizeof(memory), &out).ok();
    };
    CHECK(decode(json));
    for (const auto& [key, value] : std::vector<std::pair<std::string, py::Json>>{
             {"offset", 1},
             {"offset", -1},
             {"offset", 7},
             {"width", 3},
             {"width", 0},
             {"width", -2},
             {"height", 1 << 30},
             {"channels", 2},
             {"depth", "u16"},
             {"depth", "x"},
             {"depth", 1},
             {"offset", std::numeric_limits<std::uint64_t>::max()}}) {
        py::Json bad = json;
        bad[key] = value;
        CHECK(!decode(bad));
    }
    CHECK(!decode(py::Json::array()));
    CHECK(!decode("x"));
    oi::Value out;
    CHECK(!py::decodeValue("std::int64_t", "x", nullptr, 0, &out).ok());
    CHECK(!py::decodeValue("Pose2D", {{"x_px", 1}}, nullptr, 0, &out).ok());
    CHECK(!py::decodeValue("std::vector<Pose2D>", py::Json::object(), nullptr, 0, &out).ok());
    CHECK(!py::decodeValue("nonsense", 1, nullptr, 0, &out).ok());
}

void testSharedBlock() {
    std::unique_ptr<py::SharedBlock> a;
    std::unique_ptr<py::SharedBlock> b;
    CHECK(py::SharedBlock::create(100000, &a).ok());
    CHECK(py::SharedBlock::create(1, &b).ok());
    CHECK(a->name() != b->name());
#if !defined(_WIN32)
    CHECK(a->name().size() <= 31);  // macOS 的上限
#endif
    CHECK(a->size() == 100000);
    CHECK(a->data()[99999] == 0);
    a->dropName();
    a->data()[99999] = 5;
    CHECK(a->data()[99999] == 5);
}

void testNames() {
    for (const char* good : {"a", "dark_spots", "x2"}) CHECK(py::isValidScriptName(good));
    CHECK(py::isValidScriptName(std::string(48, 'a')));
    CHECK(!py::isValidScriptName(std::string(49, 'a')));
    for (const char* bad : {"", "A", "2x", "_a", "a-b", "a b", "a.b", "for", "yield", "中文"}) {
        CHECK(!py::isValidScriptName(bad));
    }
}

// ---------------------------------------------------------------------------

// 一个目录里放一个脚本，用假的 Python 读出来。
struct Setup {
    explicit Setup(const std::string& name) : dir(g_dir / fs::u8path(name)) {
        runtime.python = OI_FAKE_PYTHON_PATH;
        runtime.worker = "worker.py";
    }

    std::unique_ptr<oi::IOperator> make(const std::string& source) {
        py::ScriptReader reader(runtime, dir.u8string());
        py::ScriptProblem problem;
        const oi::Status st = reader.read("fake", source, &script, &problem);
        CHECK(st.ok());
        return st.ok() ? py::createPythonOperator(script) : nullptr;
    }
    std::string log() const { return readFile(dir / ".log" / "fake.txt"); }

    fs::path dir;
    py::Runtime runtime;
    std::shared_ptr<const py::Script> script;
};

oi::Status runOnce(oi::IOperator* op, const oi::Image& image, oi::Image* out = nullptr) {
    oi::Context ctx;
    ctx.set("in.image", image);
    const oi::Status st = op->run(ctx, {"in.image"}, {"n.image"});
    if (st.ok() && out != nullptr) *out = *ctx.get<oi::Image>("n.image");
    return st;
}

void testRun() {
    Setup setup("正常");
    auto op = setup.make("noise");
    CHECK(op->info().name == "python.fake");
    CHECK(op->info().label == "假的");
    CHECK(op->info().params.size() == 1 && op->info().params[0].name == "timeout_ms");
    CHECK(op->init({}).ok());
    // 越来越大、又变小的图，各种宽度。
    for (const int size : {10, 1000, 3, 257, 3000}) {
        oi::Image image = grayImage(size, size / 2 + 1, 41);
        image.timestamp_ns = 77;
        image.camera_id = "cam";
        image.calibration_id = "calib";
        oi::Image out;
        const oi::Status st = runOnce(op.get(), image, &out);
        CHECK(st.ok());
        CHECK(out.width == size && out.height == size / 2 + 1 && out.data[0] == 42);
        CHECK(!out.empty() && out.data[out.stride * out.height - 1] == 42);
        // 一样大的图带上原来的标定。
        CHECK(out.timestamp_ns == 77 && out.camera_id == "cam" && out.calibration_id == "calib");
    }
    CHECK(runOnce(op.get(), oi::Image{}).code() == StatusCode::kNotFound);
    oi::Context empty;
    CHECK(op->run(empty, {"in.image"}, {"n.image"}).code() == StatusCode::kNotFound);
    CHECK(op->run(empty, {}, {"n.image"}).code() == StatusCode::kInvalidArgument);
    CHECK(op->init({{"timeout_ms", std::int64_t{0}}}).code() == StatusCode::kInvalidArgument);
    op.reset();
    // 让它自己收了尾，不是直接杀掉的。
    CHECK(setup.log().find("goodbye") != std::string::npos);
}

int blocksUsed(const std::string& log) {
    std::set<std::string> names;
    std::istringstream lines(log);
    for (std::string line; std::getline(lines, line);) {
        if (line.rfind("in ", 0) == 0) names.insert(line);
    }
    return static_cast<int>(names.size());
}

void testKeptInputsGetNewMemory() {
    for (const bool keeps : {false, true}) {
        Setup setup(keeps ? "keeps" : "does not");
        auto op = setup.make(keeps ? "keeps" : "");
        CHECK(op->init({}).ok());
        for (int i = 0; i < 3; ++i) CHECK(runOnce(op.get(), grayImage(8, 8, 1)).ok());
        op.reset();
        CHECK(blocksUsed(setup.log()) == (keeps ? 3 : 1));
    }
}

// 电脑很忙时，停在哪一行可能超时以后才说得出来。
void testLateLine() {
    Setup setup("late line");
    auto op = setup.make("hang, says late");
    CHECK(op->init({{"timeout_ms", std::int64_t{1000}}}).ok());
    const oi::Status st = runOnce(op.get(), grayImage(8, 8, 13));
    CHECK(st.code() == StatusCode::kDeadlineExceeded);
    CHECK(st.message() == "line 7: run() took longer than 1000 ms");
}

void testCrashAndHang() {
    for (const std::string what : {"crash", "hang", "close output"}) {
        Setup setup(what);
        auto op = setup.make(what + ", slow start");
        CHECK(op->init({{"timeout_ms", std::int64_t{2000}}}).ok());
        const std::uint8_t trigger = what == "close output" ? 1 : 13;
        if (trigger == 13) CHECK(runOnce(op.get(), grayImage(8, 8, 1)).ok());
        const auto start = std::chrono::steady_clock::now();
        const oi::Status st = runOnce(op.get(), grayImage(8, 8, trigger));
        const auto took = std::chrono::steady_clock::now() - start;
        CHECK(took < std::chrono::milliseconds(what == "hang" ? 3500 : 1800));
        if (what == "hang") {
            CHECK(st.code() == StatusCode::kDeadlineExceeded);
            CHECK(st.message() == "line 7: run() took longer than 2000 ms");
        } else {
            CHECK(st.code() == StatusCode::kUnavailable);
            CHECK(st.message().find("see the log of python.fake") != std::string::npos);
        }
        if (what == "crash") CHECK(st.message().find("exit code 3") != std::string::npos);
        // 下一件等它重起好，照常。
        if (trigger == 13) {
            oi::Image out;
            CHECK(runOnce(op.get(), grayImage(8, 8, 1), &out).ok());
            CHECK(!out.empty() && out.data[0] == 2);
        }
    }
}

void testRestartTakesLongerThanOneRun() {
    Setup setup("slow restart");
    auto op = setup.make("crash, slow start");  // 起一次 300 ms
    CHECK(op->init({{"timeout_ms", std::int64_t{100}}}).ok());
    CHECK(!runOnce(op.get(), grayImage(8, 8, 13)).ok());
    // 这几件等不到，不过它一直在起，不从头来。
    int failed = 0;
    while (failed < 40 && !runOnce(op.get(), grayImage(8, 8, 1)).ok()) ++failed;
    CHECK(failed >= 1 && failed < 20);
}

void testBadAnswers() {
    for (const std::string what : {"no outputs", "huge", "outside", "wrong type", "negative"}) {
        Setup setup(what);
        auto op = setup.make(what);
        CHECK(op->init({}).ok());
        for (int i = 0; i < 2; ++i) {
            const oi::Status st = runOnce(op.get(), grayImage(8, 8, 1));
            CHECK(st.code() == StatusCode::kInternal);
            if (st.code() != StatusCode::kInternal)
                std::cerr << what << ": " << st.message() << "\n";
        }
    }
}

void testInitFails() {
    Setup setup("init fails");
    auto op = setup.make("init crashes");
    const oi::Status st = op->init({});
    CHECK(st.code() == StatusCode::kUnavailable);
    CHECK(st.message().find("exit code 9") != std::string::npos);

    setup.runtime.worker = "wrong_protocol";
    py::ScriptReader reader(setup.runtime, setup.dir.u8string());
    py::Versions versions;
    CHECK(reader.versions(&versions).message().find("protocol 99") != std::string::npos);

    py::Runtime missing = setup.runtime;
    missing.python = (g_dir / "no_python").u8string();
    py::ScriptReader none(missing, setup.dir.u8string());
    py::ScriptProblem problem;
    std::shared_ptr<const py::Script> script;
    CHECK(none.read("a", "", &script, &problem).code() == StatusCode::kUnavailable);
}

void testRegister() {
    Setup setup("登记");
    writeFile(setup.dir / "good.py", "");
    writeFile(setup.dir / "crashes.py", "crash on import");
    writeFile(setup.dir / "also_good.py", "x");
    writeFile(setup.dir / "bad.py", "bad script");
    writeFile(setup.dir / "bad_info.py", "bad info");
    writeFile(setup.dir / "gpl.py", "gpl");
    writeFile(setup.dir / "Not-A-Name.py", "");
    writeFile(setup.dir / "notes.txt", "");
    fs::create_directories(setup.dir / "folder.py");
    oi::Registry registry;
    std::vector<py::ReadScript> scripts;
    py::ScriptReader reader(setup.runtime, setup.dir.u8string());
    CHECK(py::registerScripts(&reader, &registry, &scripts).ok());
    std::string names;
    for (const oi::OperatorInfo& info : registry.list()) names += info.name + " ";
    CHECK(names == "python.also_good python.good ");
    std::string problems;
    for (const py::ReadScript& s : scripts) {
        if (!s.script) problems += s.name + ":" + s.problem.text() + "\n";
        if (s.name == "bad") CHECK(s.source == "bad script");
    }
    CHECK(problems.find("Not-A-Name:the file name must be") == 0);
    CHECK(problems.find("\nbad:line 3: Oops\n") != std::string::npos);
    CHECK(problems.find("\nbad_info:bad answer") != std::string::npos);
    CHECK(problems.find("\ncrashes:importing the script crashed") != std::string::npos);
    CHECK(problems.find("\ngpl:operator 'python.gpl' declares license") != std::string::npos);
    CHECK(scripts.size() == 7);
    // 目录不在就是没有脚本。
    CHECK(py::listScripts((g_dir / "nowhere").u8string()).empty());
}

void testLogIsTrimmed() {
    Setup setup("log");
    auto op = setup.make("print a lot");
    CHECK(op->init({}).ok());
    // 运行中每隔一会儿看一次，头一次马上就看。
    CHECK(runOnce(op.get(), grayImage(8, 8, 1)).ok());
    CHECK(fs::file_size(setup.dir / ".log" / "fake.txt") < 2 * 1024 * 1024);
    const std::string log = setup.log();
    CHECK(log.rfind("end", 0) == 0);                // 从整行开始
    CHECK(log.find("\nin ") != std::string::npos);  // 正在写的进程接着写
}

void testFindRuntime() {
    const fs::path home = g_dir / "程序" / "python";
    py::Runtime runtime;
    CHECK(py::findRuntime(home.u8string(), "", &runtime).code() == StatusCode::kUnavailable);
    writeFile(home / "openinspect" / "worker.py", "");
    CHECK(py::findRuntime(home.u8string(), "", &runtime).code() == StatusCode::kUnavailable);
    CHECK(py::findRuntime(home.u8string(), OI_FAKE_PYTHON_PATH, &runtime).ok());
    CHECK(fs::u8path(runtime.python) == fs::u8path(OI_FAKE_PYTHON_PATH));
    CHECK(runtime.worker == (home / "openinspect" / "worker.py").u8string());
}

// 装包的程序是假的，只看目录怎么换、怎么删。
void testPackages() {
    Setup setup("包");
    const fs::path root = setup.dir / ".packages";
    const fs::path file = g_dir / "upload";
    writeFile(file, "wheel");
    const auto files = [&](const std::string& name) {
        return std::vector<py::PackageFile>{{file.u8string(), name}};
    };
    py::PackageProblem problem;
    bool changed = false;
    py::PackageStore store(setup.dir.u8string());
    store.load();
    CHECK(store.list().empty() && !store.dir());

    CHECK(store.change(setup.runtime, files("extra-1.0.whl"), "", &problem, &changed).ok());
    CHECK(changed && store.list().size() == 1);
    CHECK(store.list()[0].name == "extra" && store.list()[0].file == "extra-1.0.whl");
    std::shared_ptr<const std::string> first = store.dir();
    CHECK(first && fs::u8path(*first) == root / "1" / "site");
    CHECK(fs::exists(fs::u8path(*first) / "extra"));

    // 脚本看得到装好的包。
    setup.runtime.packages = first;
    CHECK(setup.make("import extra") != nullptr);
    setup.script.reset();

    // 不行的、出了错的什么都不变，也不留东西。
    const auto fails = [&](const std::vector<py::PackageFile>& add, const std::string& remove) {
        const oi::Status st = store.change(setup.runtime, add, remove, &problem, &changed);
        CHECK(!st.ok() && !changed && store.dir() == first && store.list().size() == 1);
        return st.code();
    };
    CHECK(fails(files("bad-1.0.whl"), "") == StatusCode::kInvalidArgument);
    CHECK(problem.reason == "bad_package" && problem.message == "no");
    CHECK(fails(files("lonely-1.0.whl"), "") == StatusCode::kFailedPrecondition);
    CHECK(problem.reason == "missing_packages" && problem.names[0] == "scipy>=1.14");
    CHECK(fails({}, "needed") == StatusCode::kFailedPrecondition);
    CHECK(problem.reason == "package_in_use");
    CHECK(fails(files("crash-1.0.whl"), "") == StatusCode::kInternal && problem.reason.empty());
    CHECK(fails(files("noise-1.0.whl"), "") == StatusCode::kInternal);
    CHECK(store.change(setup.runtime, {}, "unknown", &problem, &changed).ok() && !changed);
    CHECK(std::distance(fs::directory_iterator(root), {}) == 1);

    // 换下来的还有人用就留着，没人用了才删。
    CHECK(store.change(setup.runtime, files("other-2.0.whl"), "", &problem, &changed).ok());
    CHECK(changed && store.list().size() == 2 && *store.dir() != *first);
    store.sweep();
    CHECK(fs::exists(fs::u8path(*first)));
    const fs::path old = fs::u8path(*first);
    first.reset();
    setup.runtime.packages.reset();
    store.sweep();
    CHECK(!fs::exists(old) && fs::exists(fs::u8path(*store.dir()) / "extra"));

    // 重新打开：装到一半的、写坏了的不算，编号接着往上走。
    fs::create_directories(root / "50" / "site");
    writeFile(root / "60" / "packages.json", "[{");
    fs::create_directories(root / "not a number");
    py::PackageStore again(setup.dir.u8string());
    again.load();
    CHECK(again.list().size() == 2 && again.dir() && *again.dir() == *store.dir());
    CHECK(fs::exists(root / "50"));  // 只看不删
    again.sweep();
    CHECK(!fs::exists(root / "50") && !fs::exists(root / "60") &&
          fs::exists(root / "not a number"));
    CHECK(again.change(setup.runtime, {}, "extra", &problem, &changed).ok() && changed);
    CHECK(again.change(setup.runtime, {}, "other", &problem, &changed).ok() && changed);
    CHECK(again.list().empty() && !again.dir());
    py::PackageStore empty(setup.dir.u8string());
    empty.load();
    CHECK(empty.list().empty() && !empty.dir());

    // 装到一半服务要退出。
    const auto start = std::chrono::steady_clock::now();
    std::thread stop([&] {
        for (int i = 0; i < 1000; ++i) {
            if (readFile(setup.dir / ".log" / "_packages.txt").find("hanging") !=
                std::string::npos) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        again.cancel();
    });
    CHECK(again.change(setup.runtime, files("hang-1.0.whl"), "", &problem, &changed).code() ==
          StatusCode::kUnavailable);
    stop.join();
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(20));
    CHECK(again.change(setup.runtime, files("extra-1.0.whl"), "", &problem, &changed).code() ==
          StatusCode::kUnavailable);
}

}  // namespace

int main() {
    g_dir = fs::temp_directory_path() / fs::u8path("oi_python_host_tests_中文");
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir);

    testValues();
    testSharedBlock();
    testNames();
    testRun();
    testKeptInputsGetNewMemory();
    testCrashAndHang();
    testLateLine();
    testRestartTakesLongerThanOneRun();
    testBadAnswers();
    testInitFails();
    testRegister();
    testLogIsTrimmed();
    testFindRuntime();
    testPackages();

    fs::remove_all(g_dir, ec);
    if (g_failures == 0) std::cout << "all passed\n";
    return g_failures;
}
