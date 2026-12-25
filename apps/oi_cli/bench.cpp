// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "bench.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <locale>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "bench_stats.h"
#include "image_io.h"
#include "oi/flow.h"
#include "oi/plugin_loader.h"
#include "python_cli.h"

namespace oi {
namespace cli {
namespace {

constexpr int kExitOk = 0;
constexpr int kExitError = 1;
constexpr std::int64_t kMaxRepeat = 1000000;
constexpr std::size_t kMaxTotalRuns = 1000000;
constexpr std::int64_t kMaxWarmup = 1000;

void printBenchUsage() {
    std::cerr << "usage:\n"
                 "  oi_cli bench <flow.json> <image-or-dir>... [--plugins <dir>] "
                 "[--repeat <N>] [--warmup <M>] [--csv <file>]\n"
                 "               [--python-dir <dir>] [--python <interpreter>]\n";
}

bool parseIntInRange(const std::string& text, std::int64_t lo, std::int64_t hi, std::int64_t* out) {
    if (text.empty()) return false;
    std::int64_t v = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto res = std::from_chars(begin, end, v);
    if (res.ec != std::errc() || res.ptr != end || v < lo || v > hi) return false;
    *out = v;
    return true;
}

std::string fmtFixed(double v, int precision) {
    if (v == 0.0) v = 0.0;
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os.setf(std::ios::fixed);
    os.precision(precision);
    os << v;
    return os.str();
}

std::string fmtFull(double v) {
    if (v == 0.0) v = 0.0;
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os.precision(std::numeric_limits<double>::max_digits10);
    os << v;
    return os.str();
}

void writeCsvRow(std::ostream& os, std::size_t run_index, const std::string& image_path,
                 const std::string& output_key, const std::string& index_str,
                 const std::string& field_name, const std::string& unit, double value) {
    if (!std::isfinite(value)) return;
    os << run_index << ',' << csvEscape(image_path) << ',' << csvEscape(output_key) << ','
       << csvEscape(index_str) << ',' << csvEscape(field_name) << ',' << csvEscape(unit) << ','
       << fmtFull(value) << '\n';
}

// 展开文件或目录参数；目录不递归，按文件名排序，只保留当前构建支持的图片扩展名。
bool expandImageInputs(const std::vector<std::string>& inputs, std::vector<std::string>* out) {
    namespace fs = std::filesystem;
    for (const auto& raw : inputs) {
        const fs::path p = fs::u8path(raw);
        std::error_code ec;
        if (fs::is_directory(p, ec) && !ec) {
            std::vector<std::pair<std::string, std::string>> entries;
            fs::directory_iterator it(p, ec);
            if (ec) {
                std::cerr << "error: " << raw << ": " << ec.message() << "\n";
                return false;
            }
            for (const fs::directory_iterator end; it != end; it.increment(ec)) {
                if (ec) {
                    std::cerr << "error: " << raw << ": " << ec.message() << "\n";
                    return false;
                }
                std::error_code file_ec;
                if (!it->is_regular_file(file_ec) || file_ec) continue;
                const fs::path ep = it->path();
                if (!isSupportedImageExtension(ep.extension().u8string())) continue;
                entries.emplace_back(ep.filename().u8string(), ep.u8string());
            }
            if (entries.empty()) {
                std::cerr << "error: no supported image files in " << raw << "\n";
                return false;
            }
            std::sort(entries.begin(), entries.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
            for (auto& e : entries) out->push_back(std::move(e.second));
        } else {
            out->push_back(raw);
        }
    }
    return !out->empty();
}

void printFieldLine(const FieldAccumulator& f, std::size_t total_runs) {
    std::cout << "  " << f.name;
    if (!f.unit.empty()) std::cout << " (" << f.unit << ")";
    std::cout << ": n=" << f.stats.count() << "/" << total_runs;
    if (f.stats.empty()) {
        std::cout << " mean=- std=- min=- max=- range=-";
    } else {
        std::cout << " mean=" << fmtFixed(f.stats.mean(), 4)
                  << " std=" << (f.stats.hasStd() ? fmtFixed(f.stats.sampleStd(), 4) : "-")
                  << " min=" << fmtFixed(f.stats.min(), 4) << " max=" << fmtFixed(f.stats.max(), 4)
                  << " range=" << fmtFixed(f.stats.range(), 4);
    }
    if (f.has_verdict) {
        std::cout << " pass=" << f.pass_count << " fail=" << f.fail_count
                  << " unknown=" << f.unknown_count;
    }
    std::cout << "\n";
}

void printOutputs(const std::vector<OutputAccumulator>& outputs, std::size_t total_runs) {
    for (const auto& out : outputs) {
        if (!out.seen) {
            std::cout << out.key << ": (missing)\n";
        } else if (!out.supported) {
            std::cout << out.key << ": (not summarized: " << out.type_name << ")\n";
        } else if (out.is_vector && out.groups.empty()) {
            std::cout << out.key << ": empty in all runs\n";
        } else {
            for (const auto& group : out.groups) {
                std::cout << out.key;
                if (group.index >= 0) std::cout << "[" << group.index << "]";
                std::cout << ":\n";
                for (const auto& field : group.fields) printFieldLine(field, total_runs);
            }
        }
    }
}

struct NodeTiming {
    std::string node_id;
    std::string op;
    std::vector<double> ms;
};

void printTiming(const std::vector<NodeTiming>& nodes, const std::vector<double>& total_ms,
                 std::size_t total_runs) {
    std::cout << "\ntiming (ms, " << total_runs << " run(s)):\n";
    for (const auto& node : nodes) {
        const TimingSummary s = summarizeTimings(node.ms);
        std::cout << "  " << node.node_id << " (" << node.op << "): mean=" << fmtFixed(s.mean, 3)
                  << " p50=" << fmtFixed(s.p50, 3) << " p95=" << fmtFixed(s.p95, 3)
                  << " max=" << fmtFixed(s.max, 3) << "\n";
    }
    const TimingSummary total = summarizeTimings(total_ms);
    std::cout << "  total: mean=" << fmtFixed(total.mean, 3) << " p50=" << fmtFixed(total.p50, 3)
              << " p95=" << fmtFixed(total.p95, 3) << " max=" << fmtFixed(total.max, 3) << "\n";
}

}  // namespace

int runBenchCommand(const std::vector<std::string>& args) {
    std::string plugin_dir = "plugins";
    PythonArgs python;
    std::string csv_path;
    std::int64_t repeat = 1;
    std::int64_t warmup = 1;
    std::vector<std::string> positional;

    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "-h" || a == "--help") {
            printBenchUsage();
            return kExitOk;
        }
        const bool has_value = i + 1 < args.size();
        if (a == "--plugins" && has_value) {
            plugin_dir = args[++i];
        } else if (parsePythonArg(args, &i, &python)) {
            continue;
        } else if (a == "--repeat" && has_value) {
            if (!parseIntInRange(args[++i], 1, kMaxRepeat, &repeat)) {
                std::cerr << "error: --repeat must be an integer in [1, " << kMaxRepeat << "]\n";
                return kExitError;
            }
        } else if (a == "--warmup" && has_value) {
            if (!parseIntInRange(args[++i], 0, kMaxWarmup, &warmup)) {
                std::cerr << "error: --warmup must be an integer in [0, " << kMaxWarmup << "]\n";
                return kExitError;
            }
        } else if (a == "--csv" && has_value) {
            csv_path = args[++i];
        } else if (a.size() >= 2 && a.compare(0, 2, "--") == 0) {
            std::cerr << "error: unknown or incomplete option " << a << "\n";
            printBenchUsage();
            return kExitError;
        } else {
            positional.push_back(a);
        }
    }
    if (positional.size() < 2) {
        printBenchUsage();
        return kExitError;
    }

    const std::string& flow_path = positional[0];
    std::vector<std::string> image_paths;
    if (!expandImageInputs(std::vector<std::string>(positional.begin() + 1, positional.end()),
                           &image_paths)) {
        return kExitError;
    }

    const std::size_t num_images = image_paths.size();
    const std::size_t repeat_count = static_cast<std::size_t>(repeat);
    // 用除法比较避免乘法溢出；限制每个耗时数组最多约 8 MB，防止 std::bad_alloc 终止程序。
    if (num_images > kMaxTotalRuns / repeat_count) {
        std::cerr << "error: too many runs: " << num_images << " image(s) x repeat " << repeat;
        if (num_images <= std::numeric_limits<std::uint64_t>::max() / repeat_count) {
            std::cerr << " = "
                      << (static_cast<std::uint64_t>(num_images) *
                          static_cast<std::uint64_t>(repeat_count));
        } else {
            std::cerr << " = >" << std::numeric_limits<std::uint64_t>::max();
        }
        std::cerr << ", must not exceed " << kMaxTotalRuns << "\n";
        return kExitError;
    }
    const std::size_t total_runs = num_images * repeat_count;

    Registry registry;
    PluginLoader loader;
    for (const auto& st : loader.loadDirectory(plugin_dir, registry)) {
        std::cerr << "[plugin error] " << st.message() << "\n";
    }
    loadPythonOperators(python, flow_path, &registry,
                        [](const std::string& line) { std::cerr << line << "\n"; });

    std::unique_ptr<Flow> flow;
    Status st = Flow::fromFile(flow_path, registry, &flow);
    if (!st.ok()) {
        std::cerr << "error: " << st.message() << "\n";
        return kExitError;
    }
    const auto& inputs = flow->inputs();
    if (inputs.size() != 1 || inputs[0].type != "Image") {
        std::cerr << "error: oi_cli bench needs a flow with exactly one input of type Image\n";
        return kExitError;
    }
    const std::string input_key = "input." + inputs[0].name;

    std::ofstream csv_file;
    if (!csv_path.empty()) {
        try {
            csv_file.open(std::filesystem::u8path(csv_path), std::ios::binary);
            csv_file.imbue(std::locale::classic());
            // UTF-8 带 BOM，方便 Windows 上用 Excel 直接打开不乱码。
            csv_file << "\xEF\xBB\xBF"
                     << "run,image,output,index,field,unit,value\n";
            if (!csv_file) {
                std::cerr << "error: cannot write " << csv_path << "\n";
                return kExitError;
            }
        } catch (const std::exception& e) {
            std::cerr << "error: cannot write " << csv_path << ": " << e.what() << "\n";
            return kExitError;
        }
    }

    std::vector<OutputAccumulator> outputs;
    outputs.reserve(flow->outputs().size());
    for (const auto& key : flow->outputs()) {
        OutputAccumulator acc;
        acc.key = key;
        outputs.push_back(std::move(acc));
    }
    std::vector<NodeTiming> node_timings;
    std::vector<double> total_ms;
    total_ms.reserve(total_runs);
    std::size_t run_index = 0;

    for (std::size_t img_idx = 0; img_idx < image_paths.size(); ++img_idx) {
        const std::string& img_path = image_paths[img_idx];
        Image image;
        st = readImage(img_path, &image);
        if (!st.ok()) {
            std::cerr << "error: " << img_path << ": " << st.message() << "\n";
            return kExitError;
        }
        if (img_idx == 0) {
            for (std::int64_t w = 0; w < warmup; ++w) {
                Context ctx;
                ctx.set(input_key, image);
                st = flow->run(ctx, nullptr);
                if (!st.ok()) {
                    std::cerr << "error: " << img_path << ": " << st.message() << "\n";
                    return kExitError;
                }
            }
        }
        for (std::int64_t r = 0; r < repeat; ++r) {
            ++run_index;
            Context ctx;
            ctx.set(input_key, image);
            FlowRunReport report;
            st = flow->run(ctx, &report);
            if (!st.ok()) {
                std::cerr << "error: " << img_path << ": " << st.message() << "\n";
                return kExitError;
            }
            for (auto& out : outputs) {
                if (const Value* value = ctx.find(out.key)) {
                    const ExtractedValue extracted = extractValueFields(*value);
                    out.addExtracted(extracted);
                    if (csv_file.is_open() && extracted.supported) {
                        for (const auto& sample : extracted.fields) {
                            const std::string idx_str =
                                sample.index >= 0 ? std::to_string(sample.index) : "";
                            writeCsvRow(csv_file, run_index, img_path, out.key, idx_str,
                                        sample.name, sample.unit, sample.value);
                        }
                    }
                }
            }
            if (node_timings.empty()) {
                node_timings.reserve(report.nodes.size());
                for (const auto& node : report.nodes) {
                    NodeTiming nt;
                    nt.node_id = node.node_id;
                    nt.op = node.op;
                    nt.ms.reserve(total_runs);
                    node_timings.push_back(std::move(nt));
                }
            }
            for (std::size_t j = 0; j < report.nodes.size() && j < node_timings.size(); ++j) {
                node_timings[j].ms.push_back(report.nodes[j].elapsed_ms);
                if (csv_file.is_open()) {
                    writeCsvRow(csv_file, run_index, img_path, "timing", "",
                                report.nodes[j].node_id, "ms", report.nodes[j].elapsed_ms);
                }
            }
            total_ms.push_back(report.total_ms);
            if (csv_file.is_open()) {
                writeCsvRow(csv_file, run_index, img_path, "timing", "", "total", "ms",
                            report.total_ms);
                if (!csv_file) {
                    std::cerr << "error: cannot write " << csv_path << "\n";
                    return kExitError;
                }
            }
        }
    }
    if (csv_file.is_open()) {
        csv_file.flush();
        if (!csv_file) {
            std::cerr << "error: cannot write " << csv_path << "\n";
            return kExitError;
        }
    }

    std::cout << "flow: " << (flow->name().empty() ? flow_path : flow->name()) << "\n";
    std::cout << "images: " << image_paths.size() << " file(s), repeat " << repeat << ", warmup "
              << warmup << ", " << total_runs << " run(s)\n\n";
    printOutputs(outputs, total_runs);
    printTiming(node_timings, total_ms, total_runs);
    return kExitOk;
}

}  // namespace cli
}  // namespace oi
