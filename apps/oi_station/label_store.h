// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 在界面里标注（docs/api/service-api.md 3.23）：读、存数据集的标注，两个人同时标的时候不互相盖掉。
// 标注的内容和检查在 LabelDocument，文件怎么放在 DatasetStore。线程安全。
#pragma once

#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "api_json.h"
#include "dataset_store.h"
#include "label_document.h"
#include "label_suggestions.h"
#include "oi/status.h"

namespace oi {
namespace station {

// 每个操作都现看磁盘上的标注变了没有。*out 是返回的正文。出错时 *reason 是接口文档里的 reason
// 或者空：
// "dataset_not_found"、"file_not_found"（kNotFound），"dataset_mismatch"、"bad_labels"、"bad_class"
// （kInvalidArgument），"dataset_not_ready"、"class_in_use"、"revision_mismatch"（kFailedPrecondition）。
class LabelStore {
public:
    // 记着的数据集，多了就忘掉最久没用的。
    static constexpr std::size_t kMaxCached = 4;

    explicit LabelStore(std::shared_ptr<DatasetStore> datasets) : datasets_(std::move(datasets)) {}

    // 类别和每张图标了没有。
    Status images(const std::string& dataset, Json* out, std::string* reason);

    // 一张图的标注。revision 是请求里 If-Match 的；*bad_object 是第几个目标不对，没有时为 -1。
    Status labels(const std::string& dataset, const std::string& path, Json* out,
                  std::string* reason);
    Status putLabels(const std::string& dataset, const std::string& path,
                     const std::string& revision, const Json& body, Json* out, int* bad_object,
                     std::string* reason);
    Status clearLabels(const std::string& dataset, const std::string& path, std::string* reason);

    // 换掉类别。*changes 是审计日志里写的。
    Status putClasses(const std::string& dataset, const std::string& revision, const Json& body,
                      Json* out, Json* changes, std::string* reason);

    // 要自动标哪些图：还没标的，和自动标过、还没确认的。class_ids 里有不认识的类别时返回
    // kInvalidArgument。*files 是图片所在的目录。
    Status unlabeled(const std::string& dataset, const std::vector<int>& class_ids,
                     std::vector<std::string>* paths, std::string* files, std::string* reason);
    // 收下训练程序写的 suggestions.json，换掉这些图以前自动标的；这期间人标好了的图不动。
    // *out 是任务的结果：几张图里找到了东西、一共几个。
    Status suggest(const std::string& dataset, const std::string& text, Json* out);

private:
    struct Entry {
        std::string dataset;
        std::string stamp;  // 读的时候文件的样子，变了就重新读
        LabelDocument document;
        std::string suggestions_stamp;
        LabelSuggestions suggestions;
    };

    // 找到数据集，读出它的标注，放在 cache_ 的最前面。
    Status load(const std::string& dataset, DatasetInfo* info, std::string* reason);
    Status read(const DatasetInfo& info, LabelDocument* out, std::string* reason) const;
    // 自动标的：文件变了、类别变了就重新读。读不懂的当成没有，不耽误人标。
    static void readSuggestions(const DatasetInfo& info, Entry* entry);
    static std::string suggestionsStamp(const DatasetInfo& info, const LabelDocument& document);
    // 把 cache_ 最前面的存到磁盘上；没存成就忘掉它，下次重新读。
    Status save();
    Status saveSuggestions(const DatasetInfo& info);

    const std::shared_ptr<DatasetStore> datasets_;
    std::mutex mutex_;
    std::list<Entry> cache_;  // 最近用的在前
};

}  // namespace station
}  // namespace oi
