// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 模型库（docs/api/service-api.md 3.18）：工位文件旁边 models/ 目录里的模型，一个模型一个子目录，
// 里面是 model.onnx 和 model.json，可以另有 train_report.json 和 checkpoint.pth。每次都现看磁盘，
// 直接拷进去的模型也认。以 . 开头的子目录是导入、删除做到一半的，不算模型。
#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "api_json.h"
#include "oi/station.h"
#include "oi/status.h"

namespace oi {
namespace station {

struct ModelInfo {
    std::string name;
    std::string dir;  // 目录的绝对路径，写法同 displayPath()
    Json meta;        // model.json 的内容；用不了时为 null，这时 problem_code 不为空
    // "missing_file"：缺 model.onnx 或 model.json；"bad_model"：model.json 读不了、不合格式。
    std::string problem_code;
    std::string problem_message;
    bool evaluation_only = false;
    std::optional<double> suggested_threshold;
    bool can_continue = false;
    std::uint64_t size_bytes = 0;
    std::chrono::system_clock::time_point time;  // model.onnx 的修改时间，没有时用目录的
    Json report;  // train_report.json 的内容，没有或读不了时为 null
};

// 一个工位保存着的流程用到了什么。
struct FlowPaths {
    std::string station;
    // 所有路径参数（名字以 _path 结尾）解析后的绝对路径，写法同 displayPath()。
    std::vector<std::string> paths;
    // 各个节点的算子。
    std::set<std::string> ops{};
};

// 流程文件读不了的工位不列出来。
std::vector<FlowPaths> readFlowPaths(const StationFile& file);

// 哪些工位的流程用到了目录 dir 里的文件，按工位文件里的顺序。
std::vector<std::string> stationsUsing(const std::vector<FlowPaths>& flows, const std::string& dir);

// 哪些工位的流程用到了文件 path（写法同 displayPath()），按工位文件里的顺序。
std::vector<std::string> stationsUsingFile(const std::vector<FlowPaths>& flows,
                                           const std::string& path);

// 哪些工位的流程里有算子 op，按工位文件里的顺序。
std::vector<std::string> stationsUsingOperator(const std::vector<FlowPaths>& flows,
                                               const std::string& op);

class ModelLibrary {
public:
    // dir 是 models/ 目录（UTF-8 路径），不用先建好。
    explicit ModelLibrary(std::string dir);

    // 清掉上次服务退出时导入、删除做到一半的目录。服务启动时调用。
    void cleanUp();

    // 全部模型，按修改时间从新到旧。
    std::vector<ModelInfo> list() const;

    // 名字完全一样的模型，不在时返回 false。
    bool find(const std::string& name, ModelInfo* out) const;

    // 模型里可以下载的文件（model.onnx、model.json、train_report.json）的路径。别的文件名、文件不在时
    // 返回 false。
    static bool downloadPath(const ModelInfo& model, const std::string& file, std::string* path);

    // 导入：files 是文件名到现在的路径，至少有 model.onnx 和
    // model.json。先检查，再把文件挪进一个临时 目录，最后改名，不会留下半个模型。出错时 *reason 是
    // "bad_name"、"bad_model"（kInvalidArgument）、
    // "model_exists"（kAlreadyExists）或空（kInternal）。检查不通过时文件都还在原处。
    Status import(const std::string& name, const std::map<std::string, std::string>& files,
                  ModelInfo* out, std::string* reason);

    // 删掉整个目录；本来就不在时返回成功，*removed 为 false。文件正开着（Windows 上不让挪）时返回
    // kFailedPrecondition，什么都没删。
    Status remove(const std::string& name, bool* removed);

private:
    const std::string dir_;
    std::mutex mutex_;  // 导入、删除一次只做一个
};

}  // namespace station
}  // namespace oi
