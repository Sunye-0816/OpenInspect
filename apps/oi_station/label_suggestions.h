// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 自动标出来、等人确认的目标（docs/api/service-api.md 3.23 的 suggested）。和训练程序写的
// suggestions.json 格式一样，存在数据集目录里，不在 files/ 里，所以检查、训练都看不到：
//   {"images": [{"path", "width", "height", "objects": [{"class_id", "box", "polygons",
//   "score"}]}]}
#pragma once

#include <map>
#include <string>
#include <vector>

#include "label_document.h"
#include "oi/status.h"

namespace oi {
namespace station {

class LabelSuggestions {
public:
    struct Image {
        ImageLabels labels;
        std::vector<double> scores;  // 和 labels.objects 一一对应，0~1
    };

    // 键是相对数据集 files/ 的路径。什么都没找到的图也在里面，目标是空的。
    const std::map<std::string, Image>& images() const { return images_; }
    // 没自动标过、什么都没找到时为空指针。
    const Image* find(const std::string& path) const;

    void set(const std::string& path, Image image) { images_[path] = std::move(image); }
    void clear(const std::string& path) { images_.erase(path); }

    std::string toJson() const;
    // 类别按 document 查，已经删掉的类别的目标不要。
    static Status fromJson(const std::string& text, const LabelDocument& document,
                           LabelSuggestions* out);

private:
    std::map<std::string, Image> images_;
};

// 一张图的目标，写法同 objectsJson，多一个 score。
Json suggestedObjectsJson(const LabelSuggestions::Image& image);

}  // namespace station
}  // namespace oi
