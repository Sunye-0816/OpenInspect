// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练用的数据集（docs/api/service-api.md 3.20）：训练目录的 datasets/ 里，一个数据集一个子目录：
//   dataset.json  种类，新建时写；在界面里标过以后记下来
//   files/        传上来的图片和标注，原样放着；在界面里标过的，标注只有 annotations.json 一份
//   original-labels/  在界面里标以前的标注文件
//   suggestions.json  自动标出来、等人确认的（label_suggestions.h）
//   check.json    检查的结果（检查由训练程序做），和检查时文件的样子（几个、多大、最新的时间）
//   coco/         检查通过后训练程序写的统一格式，训练时读这个
// 每次都现看磁盘：检查以后文件又变了（界面传的、直接拷进去的都算），就回到“还没检查”。
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "api_json.h"
#include "oi/status.h"

namespace oi {
namespace station {

struct DatasetInfo {
    std::string name;
    std::string kind;           // "labeled" 或 "good_defect"
    std::string state;          // "unchecked"、"ready"、"invalid"；正在检查由调用者管
    std::string dir;            // 目录的绝对路径，写法同 displayPath()
    bool labeled_here = false;  // 在界面里标过（3.23）
    bool has_labels = false;    // files/ 里有标注文件，单独一个 classes.txt 不算
    std::uint64_t file_count = 0;
    std::uint64_t size_bytes = 0;
    std::chrono::system_clock::time_point time;  // 最新的文件的时间，没有文件时是新建的时间
    std::string fingerprint;                     // files/ 现在的样子，内容变了它就变
    // 上次检查的结果：{"summary", "problem_count", "problems"}。没检查过、检查以后文件又变了时为
    // null。
    Json check;
};

class DatasetStore {
public:
    static constexpr std::size_t kMaxFiles = 20000;
    // 界面里标的都存在 files/ 的这个文件里，COCO 格式。
    static constexpr const char* kLabelsFile = "annotations.json";
    static constexpr const char* kSuggestionsFile = "suggestions.json";

    // dir 是 datasets/ 目录（UTF-8 路径），不用先建好。max_files 只有测试会改。
    explicit DatasetStore(std::string dir, std::size_t max_files = kMaxFiles);

    const std::string& dir() const { return dir_; }

    // 清掉上次服务退出时删到一半的目录、收了一半的文件。
    void cleanUp();

    // 按时间从新到旧。
    std::vector<DatasetInfo> list() const;
    bool find(const std::string& name, DatasetInfo* out) const;
    // 只看 dataset.json，不数文件：只有 name、kind、dir、labeled_here。
    bool peek(const std::string& name, DatasetInfo* out) const;

    // 新建一个空的。出错时 *reason 是 "bad_name"（kInvalidArgument）、"dataset_exists"
    // （kAlreadyExists）或空。
    Status create(const std::string& name, const std::string& kind, DatasetInfo* out,
                  std::string* reason);

    // 放一个文件，同一个路径的换掉。出错时 *reason 是 "dataset_not_found"（kNotFound）、"bad_path"
    // （kInvalidArgument）、"too_many_files"、"labeled_here"（kFailedPrecondition）或空。
    Status putFile(const std::string& name, const std::string& path, const std::string& bytes,
                   std::string* reason);

    // files/ 里的图片的相对路径，按路径排序。
    std::vector<std::string> images(const DatasetInfo& dataset) const;
    // 一张图在磁盘上的完整路径，和它原样的字节。出错时 *reason 是 "dataset_not_found"、
    // "file_not_found"（kNotFound）、"bad_path"（kInvalidArgument）或空。
    Status imageFile(const std::string& name, const std::string& path, std::string* file,
                     std::string* reason) const;
    Status readImage(const std::string& name, const std::string& path, std::string* bytes,
                     std::string* reason) const;

    // 换掉 kLabelsFile。第一次时把原来的标注文件都挪到 original-labels/，再记下 labeled_here。中途
    // 断电也不会丢标注，再存一次就接着做完。
    Status saveLabels(const std::string& name, const std::string& text);

    // 换掉 kSuggestionsFile。
    Status saveSuggestions(const std::string& name, const std::string& text);

    // 记下一次检查的结果。fingerprint 是检查开始前的：检查时文件变了的话，结果不算数。
    // ok 为 false 时数据集是 "invalid"。coco_dir 是训练程序写好的统一格式，挪成数据集的
    // coco/；空的、 不在的话没有。
    Status saveCheck(const std::string& name, const std::string& fingerprint, bool ok,
                     const Json& result, const std::string& coco_dir = "");

    // 删掉整个目录；本来就不在时返回成功，*removed 为 false。文件正开着时返回 kFailedPrecondition。
    Status remove(const std::string& name, bool* removed);

private:
    const std::string dir_;
    const std::size_t max_files_;
    mutable std::mutex mutex_;  // 新建、删除、放文件的改名一次只做一个
    // 每个数据集有几个文件：放一个文件数一遍目录太慢（最多两万个）。第一次放的时候数。
    std::map<std::string, std::size_t> file_counts_;
    std::uint64_t next_partial_ = 0;  // 正在收的文件叫什么
};

// 数据集里的路径合不合规则（3.20）：用 / 分隔，1~4 段，每一段都合名字的规则，扩展名是图片或标注；
// good_defect 的第一段是 good 或 defect。
bool isValidDatasetPath(const std::string& kind, const std::string& path);
// 合规则，而且是图片。
bool isDatasetImage(const std::string& kind, const std::string& path);

// 读整个文件。文件不在返回 kNotFound，读不了返回 kInternal。
Status readWholeFile(const std::filesystem::path& path, std::string* out);

// 界面看的 JSON（3.20）。full 为 false 时不带 problems。
Json datasetJson(const DatasetInfo& info, bool full);

}  // namespace station
}  // namespace oi
