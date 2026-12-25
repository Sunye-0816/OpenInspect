// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// oi_cli：OpenInspect 命令行工具。
//
//   oi_cli [插件目录] [--python-dir <脚本目录>]
//       列出插件提供的算子（含中文名和每个参数的类型、默认值、范围、单位、可选值）和推理后端。
//       插件目录默认为当前工作目录下的 plugins。
//   oi_cli run <流程.json> <图片> [--plugins <插件目录>]
//       用一张图片运行流程（流程必须有且只有一个 Image 类型的输入），
//       打印流程的各个输出、每个节点的耗时和总判定。
//   oi_cli bench <流程.json> <图片或目录>... [--plugins <目录>] [--repeat <N>] [--warmup <M>]
//                [--csv <文件>]
//       在一批图片上重复运行流程（总运行次数 图片数×N 不超过 1000000），统计各输出的离散程度
//       （均值、标准差、极差）和耗时（均值、p50、p95、最大值），可选写出逐次明细 CSV，见 bench.h。
//   oi_cli calibrate --board <列>x<行> --square <毫米> --plane <图片> --out <文件>
//                    [--camera-id <ID>] <图片>...
//       用棋盘格图片标定相机和测量平面，写出标定文件（只在带 OpenCV 时可用），见 calibrate.h。
//   oi_cli cameras [--plugins <插件目录>]
//       列出已注册的相机驱动以及每个驱动找到的相机，见 camera_cli.h。
//   oi_cli grab --driver <驱动> --camera <ID 或 IP> [--feature <名>=<值>]... [--count <N>]
//               [--trigger software] [--timeout <毫秒>] --out <目录> [--plugins <插件目录>]
//       配置相机并抓取 N 帧存成 PNG（U16 存 16 位 PNG，只在带 OpenCV 时可用），见 camera_cli.h。
//   oi_cli live <工位文件> [--plugins <目录>] [--cycles <N>] [--duration <秒>]
//               [--stats-interval <秒>] [--quiet]
//       按工位文件连续取图运行流程、按需异步存图、定时统计与 Ctrl+C 停止，见 live_cli.h。
//
// run、bench、live 也能跑用 Python 写的算子（任务 045）：脚本在流程（工位）文件旁边的 python/ 里，或者用 --python-dir <目录>；
// --python <解释器> 指定用哪个 Python，见 python_cli.h。
//
// 总判定只看流程输出里的测量：有一项 FAIL 就是 FAIL，否则有 PASS 就是 PASS，都没有时为 -。
// run 的退出码：0 表示运行成功且总判定不是 FAIL，1 表示出错，2 表示总判定为 FAIL。
// 不带 OpenCV 编译时只能读 PGM/PPM；带 OpenCV（-opencv 预设）编译时还能读 PNG、JPEG、BMP 等。
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <locale>
#include <memory>
#include <sstream>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

#include "bench.h"
#include "camera_cli.h"
#include "image_io.h"
#include "live_cli.h"
#include "live_runner.h"
#include "oi/flow.h"
#include "oi/plugin_loader.h"
#include "python_cli.h"
#if defined(OI_CLI_WITH_OPENCV)
#include "calibrate.h"
#endif

namespace {

constexpr int kExitOk = 0;
constexpr int kExitError = 1;
constexpr int kExitFail = 2;

void printUsage() {
    std::cerr
        << "usage:\n"
           "  oi_cli [plugin_dir]                               list operators and inference "
           "backends\n"
           "  oi_cli run <flow.json> <image> [--plugins <dir>]  run a flow on one image\n"
           "  oi_cli bench <flow.json> <image-or-dir>... [--plugins <dir>] [--repeat <N>]\n"
           "               [--warmup <M>] [--csv <file>]        benchmark repeatability & timing\n"
           "  oi_cli calibrate --board <cols>x<rows> --square <mm> --plane <image> --out <file>\n"
           "                   [--camera-id <id>] <image>...    calibrate with a chessboard\n"
           "  oi_cli cameras [--plugins <dir>]                  list camera drivers and cameras\n"
           "  oi_cli grab --driver <driver> --camera <id-or-ip> [--feature <name>=<value>]...\n"
           "              [--count <N>] [--trigger software] [--timeout <ms>] --out <dir>\n"
           "              [--plugins <dir>]                     grab frames from a camera to PNG\n"
           "  oi_cli live <station.json> [--plugins <dir>] [--cycles <N>] [--duration <sec>]\n"
           "              [--stats-interval <sec>] [--quiet]    run stations continuously\n"
           "options for Python operators (all but calibrate, cameras and grab):\n"
           "  --python-dir <dir>      where the scripts are (default: python/ next to the flow or\n"
           "                          station file)\n"
           "  --python <interpreter>  use this Python instead of the installed one\n";
}

std::string fmt(double v, int precision = 3) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os.setf(std::ios::fixed);
    os.precision(precision);
    os << v;
    return os.str();
}

// 测量值等用最短的写法，例如 6、0.25。
std::string num(double v) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << v;
    return os.str();
}

const char* depthName(oi::PixelDepth d) {
    switch (d) {
        case oi::PixelDepth::kU8:
            return "U8";
        case oi::PixelDepth::kU16:
            return "U16";
        case oi::PixelDepth::kF32:
            return "F32";
    }
    return "?";
}

const char* verdictName(oi::Verdict v) {
    switch (v) {
        case oi::Verdict::kPass:
            return "PASS";
        case oi::Verdict::kFail:
            return "FAIL";
        case oi::Verdict::kUnknown:
            return "-";
    }
    return "?";
}

std::string describeImage(const oi::Image& img) {
    if (img.empty()) return "(empty)";
    return std::to_string(img.width) + "x" + std::to_string(img.height) + ", " +
           std::to_string(img.channels) + " channel(s), " + depthName(img.depth);
}

// 有物理坐标（calib.to_world 或卡尺标定填的）时再打印毫米坐标。
std::string describePose(const oi::Pose2D& p) {
    std::string s = "x=" + fmt(p.x_px) + " y=" + fmt(p.y_px);
    if (p.has_physical) s += " x_mm=" + fmt(p.x_mm, 4) + " y_mm=" + fmt(p.y_mm, 4);
    return s + " angle=" + fmt(p.angle_deg) + " scale=" + fmt(p.scale) + " score=" + fmt(p.score);
}

std::string describeLine(const oi::Line2D& l) {
    std::string s = "p1=(" + fmt(l.p1_px.x) + ", " + fmt(l.p1_px.y) + ") p2=(" + fmt(l.p2_px.x) +
                    ", " + fmt(l.p2_px.y) + ")";
    if (l.has_physical) {
        s += " p1_mm=(" + fmt(l.p1_mm.x, 4) + ", " + fmt(l.p1_mm.y, 4) + ") p2_mm=(" +
             fmt(l.p2_mm.x, 4) + ", " + fmt(l.p2_mm.y, 4) + ")";
    }
    return s + " rms=" + fmt(l.rms, l.has_physical ? 4 : 3) + (l.has_physical ? "mm" : "px") +
           " score=" + fmt(l.score);
}

std::string describeCircle(const oi::Circle2D& c) {
    std::string s =
        "center=(" + fmt(c.center_px.x) + ", " + fmt(c.center_px.y) + ") r=" + fmt(c.radius_px);
    if (c.has_physical) {
        s += " center_mm=(" + fmt(c.center_mm.x, 4) + ", " + fmt(c.center_mm.y, 4) +
             ") r_mm=" + fmt(c.radius_mm, 4);
    }
    return s + " rms=" + fmt(c.rms, c.has_physical ? 4 : 3) + (c.has_physical ? "mm" : "px") +
           " score=" + fmt(c.score);
}

std::string describeRegion(const oi::Region& r) {
    switch (r.kind) {
        case oi::Region::Kind::kRect:
        case oi::Region::Kind::kRotatedRect:
            return "center=(" + fmt(r.cx) + ", " + fmt(r.cy) + ") size=" + fmt(r.width) + "x" +
                   fmt(r.height) + " angle=" + fmt(r.angle_deg);
        case oi::Region::Kind::kPolygon:
            return "polygon with " + std::to_string(r.polygon.size()) + " point(s)";
        case oi::Region::Kind::kMask:
            return "mask " + describeImage(r.mask);
    }
    return "?";
}

// 把流程输出打印成人能读的几行。
struct ValuePrinter {
    std::ostream& os;
    void operator()(std::monostate) const { os << " (empty)\n"; }
    void operator()(bool v) const { os << " " << (v ? "true" : "false") << "\n"; }
    void operator()(std::int64_t v) const { os << " " << v << "\n"; }
    void operator()(double v) const { os << " " << num(v) << "\n"; }
    void operator()(const std::string& v) const { os << " " << v << "\n"; }
    void operator()(const oi::Image& v) const { os << " image " << describeImage(v) << "\n"; }
    void operator()(const oi::Region& v) const { os << " " << describeRegion(v) << "\n"; }
    void operator()(const oi::Pose2D& v) const { os << " " << describePose(v) << "\n"; }
    void operator()(const std::vector<oi::Pose2D>& v) const {
        os << " " << v.size() << " pose(s)\n";
        for (const auto& p : v) os << "  " << describePose(p) << "\n";
    }
    void operator()(const std::vector<oi::Detection>& v) const {
        os << " " << v.size() << " detection(s)\n";
        for (const auto& d : v) {
            os << "  " << d.class_name << " (" << d.class_id << ") confidence=" << fmt(d.confidence)
               << " " << describeRegion(d.box);
            if (!d.mask.empty()) {
                std::size_t pixels = 0;
                for (int y = 0; y < d.mask.height; ++y) {
                    const auto* row = d.mask.data.get() + y * d.mask.stride;
                    for (int x = 0; x < d.mask.width; ++x) pixels += row[x] != 0;
                }
                os << " mask=(" << d.mask_x << ", " << d.mask_y << ") " << d.mask.width << "x"
                   << d.mask.height << " pixels=" << pixels << " contours=" << d.contours.size();
            }
            os << "\n";
        }
    }
    void operator()(const std::vector<oi::Measurement>& v) const {
        os << " " << v.size() << " measurement(s)\n";
        for (const auto& m : v) {
            os << "  " << m.name << " = " << num(m.value) << " " << m.unit << " [" << num(m.lower)
               << ", " << num(m.upper) << "] " << verdictName(m.verdict) << "\n";
        }
    }
    void operator()(const oi::AnomalyResult& v) const {
        os << " score=" << fmt(v.score) << " heatmap " << describeImage(v.heatmap) << "\n";
    }
    void operator()(const std::vector<oi::Line2D>& v) const {
        os << " " << v.size() << " line(s)\n";
        for (const auto& l : v) os << "  " << describeLine(l) << "\n";
    }
    void operator()(const std::vector<oi::Circle2D>& v) const {
        os << " " << v.size() << " circle(s)\n";
        for (const auto& c : v) os << "  " << describeCircle(c) << "\n";
    }
};

std::vector<oi::Status> loadPlugins(const std::string& dir, oi::Registry& registry) {
    oi::PluginLoader loader;
    auto failures = loader.loadDirectory(dir, registry);
    for (const auto& st : failures) std::cerr << "[plugin error] " << st.message() << "\n";
    return failures;
}

// 一个参数写成一行，例如
//   threshold: int = 128, range [0, 255]  灰度阈值
//   word_order: string = "ABCD", one of ABCD|CDAB  字序
//   timeout_ms: int = 1000, range [1, 60000], unit ms, advanced  超时
std::string describeParamDef(const oi::ParamDef& def) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << std::setprecision(15);  // 范围 1000000 不写成 1e+06
    os << def.name << ": ";
    bool numeric = false;
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, bool>) {
                os << "bool = " << (v ? "true" : "false");
            } else if constexpr (std::is_same_v<T, std::int64_t>) {
                os << "int = " << v;
                numeric = true;
            } else if constexpr (std::is_same_v<T, double>) {
                os << "double = " << v;
                numeric = true;
            } else {
                os << "string = \"" << v << "\"";
            }
        },
        def.default_value);
    if (numeric && def.min < def.max) os << ", range [" << def.min << ", " << def.max << "]";
    if (!def.unit.empty()) os << ", unit " << def.unit;
    if (!def.choices.empty()) {
        os << ", one of ";
        for (std::size_t k = 0; k < def.choices.size(); ++k) {
            os << (k == 0 ? "" : "|") << def.choices[k].value;
        }
    }
    if (def.advanced) os << ", advanced";
    if (!def.label.empty()) os << "  " << def.label;
    return os.str();
}

void reportPython(const std::string& line) { std::cerr << line << "\n"; }

int listOperators(const std::string& dir, const oi::cli::PythonArgs& python) {
    oi::Registry registry;
    bool ok = loadPlugins(dir, registry).empty();
    oi::cli::loadPythonOperators(python, "", &registry, [&ok](const std::string& line) {
        reportPython(line);
        ok = false;
    });
    for (const auto& info : registry.list()) {
        std::cout << info.name << "  " << info.version << "  [" << info.license << "]  "
                  << info.summary << "\n";
        if (!info.label.empty()) std::cout << "    label: " << info.label << "\n";
        if (info.side_effects) std::cout << "    side effects: not run when trying a flow\n";
        for (const auto& def : info.params) std::cout << "    " << describeParamDef(def) << "\n";
    }
    const auto backends = registry.listBackends();
    if (!backends.empty()) {
        std::cout << "\ninference backends:\n";
        for (const auto& info : backends) {
            std::unique_ptr<oi::IInferenceBackend> backend;
            const bool avail = registry.createBackend(info.name, &backend).ok();
            std::cout << "  " << info.name << "  " << info.version << "  priority=" << info.priority
                      << "  " << (avail ? "available" : "unavailable") << "  [" << info.license
                      << "]";
            if (!info.summary.empty()) std::cout << "  " << info.summary;
            std::cout << "\n";
        }
    }
    return ok ? kExitOk : kExitError;
}

int runFlow(const std::string& flow_path, const std::string& image_path,
            const std::string& plugin_dir, const oi::cli::PythonArgs& python) {
    oi::Registry registry;
    loadPlugins(plugin_dir, registry);  // 个别插件加载失败时继续，用到它的流程会在加载时报错
    oi::cli::loadPythonOperators(python, flow_path, &registry, reportPython);

    std::unique_ptr<oi::Flow> flow;
    oi::Status st = oi::Flow::fromFile(flow_path, registry, &flow);
    if (!st.ok()) {
        std::cerr << "error: " << st.message() << "\n";
        return kExitError;
    }
    const auto& inputs = flow->inputs();
    if (inputs.size() != 1 || inputs[0].type != "Image") {
        std::cerr << "error: oi_cli run needs a flow with exactly one input of type Image\n";
        return kExitError;
    }
    oi::Image image;
    st = oi::cli::readImage(image_path, &image);
    if (!st.ok()) {
        std::cerr << "error: " << st.message() << "\n";
        return kExitError;
    }

    std::cout << "flow: " << (flow->name().empty() ? flow_path : flow->name()) << "\n";
    std::cout << "image: " << image_path << " (" << describeImage(image) << ")\n\n";

    oi::Context ctx;
    ctx.set("input." + inputs[0].name, image);
    oi::FlowRunReport report;
    st = flow->run(ctx, &report);

    oi::Verdict verdict = oi::Verdict::kUnknown;
    if (st.ok()) {
        for (const auto& key : flow->outputs()) {
            std::cout << key << ":";
            const oi::Value* value = ctx.find(key);
            if (value == nullptr) {
                std::cout << " (missing)\n";
                continue;
            }
            std::visit(ValuePrinter{std::cout}, *value);
        }
        verdict = oi::cli::overallVerdict(ctx, flow->outputs());
        std::cout << "\n";
    }

    std::cout << "timing:\n";
    for (const auto& node : report.nodes) {
        std::cout << "  " << node.node_id << " (" << node.op << ")  " << fmt(node.elapsed_ms)
                  << " ms" << (node.status.ok() ? "" : "  FAILED") << "\n";
    }
    std::cout << "  total  " << fmt(report.total_ms) << " ms\n";

    if (!st.ok()) {
        std::cerr << "error: " << st.message() << "\n";
        return kExitError;
    }
    std::cout << "\nverdict: " << (verdict == oi::Verdict::kUnknown ? "-" : verdictName(verdict))
              << "\n";
    return verdict == oi::Verdict::kFail ? kExitFail : kExitOk;
}

int runCommand(const std::vector<std::string>& args) {
    if (!args.empty() && (args[0] == "-h" || args[0] == "--help")) {
        printUsage();
        return kExitOk;
    }
    if (!args.empty() && args[0] == "run") {
        std::string plugin_dir = "plugins";
        oi::cli::PythonArgs python;
        std::vector<std::string> positional;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--plugins" && i + 1 < args.size()) {
                plugin_dir = args[++i];
            } else if (!oi::cli::parsePythonArg(args, &i, &python)) {
                positional.push_back(args[i]);
            }
        }
        if (positional.size() != 2) {
            printUsage();
            return kExitError;
        }
        return runFlow(positional[0], positional[1], plugin_dir, python);
    }
    if (!args.empty() && args[0] == "bench") {
        return oi::cli::runBenchCommand(std::vector<std::string>(args.begin() + 1, args.end()));
    }
    if (!args.empty() && args[0] == "calibrate") {
#if defined(OI_CLI_WITH_OPENCV)
        return oi::cli::runCalibrateCommand(std::vector<std::string>(args.begin() + 1, args.end()));
#else
        std::cerr << "error: oi_cli calibrate needs OpenCV; build with an -opencv preset\n";
        return kExitError;
#endif
    }
    if (!args.empty() && args[0] == "cameras") {
        return oi::cli::runCamerasCommand(std::vector<std::string>(args.begin() + 1, args.end()));
    }
    if (!args.empty() && args[0] == "grab") {
        return oi::cli::runGrabCommand(std::vector<std::string>(args.begin() + 1, args.end()));
    }
    if (!args.empty() && args[0] == "live") {
        return oi::cli::runLiveCommand(std::vector<std::string>(args.begin() + 1, args.end()));
    }
    oi::cli::PythonArgs python;
    std::vector<std::string> positional;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (!oi::cli::parsePythonArg(args, &i, &python)) positional.push_back(args[i]);
    }
    if (positional.size() > 1) {
        printUsage();
        return kExitError;
    }
    return listOperators(positional.empty() ? "plugins" : positional[0], python);
}

}  // namespace

int main(int argc, char** argv) {
    const int code = runCommand(std::vector<std::string>(argv + 1, argv + argc));
    // 不留给进程退出时去写：Windows 上进程退出时偶尔会丢掉还在缓冲区里的输出，退出码却是 0。
    // 输出写不出去（比如重定向到的磁盘满了）也要让调用方知道。
    std::cout.flush();
    if (!std::cout) {
        std::cerr << "error: cannot write to standard output\n";
        return code == kExitOk ? kExitError : code;
    }
    return code;
}
