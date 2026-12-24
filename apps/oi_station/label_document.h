// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一个数据集的标注（docs/api/service-api.md 3.23）在内存里的样子，和 COCO JSON
// 互相转换，检查界面发来的 目标和类别。不碰磁盘，文件由 LabelStore 管。
#pragma once

#include <array>
#include <cstddef>
#include <map>
#include <string>
#include <vector>

#include "api_json.h"
#include "oi/status.h"

namespace oi {
namespace station {

struct LabelClass {
    int id = 0;  // 从 1 开始，删掉的不再用
    std::string name;
};

struct LabelObject {
    int class_id = 0;
    std::array<double, 4> box{};                // 左、上、宽、高，原图的像素
    std::vector<std::vector<double>> polygons;  // 每个是 x1, y1, x2, y2, ...
};

struct ImageLabels {
    int width = 0;
    int height = 0;
    std::vector<LabelObject> objects;
};

// 坐标存到 0.01 像素。
class LabelDocument {
public:
    static constexpr std::size_t kMaxClasses = 200;
    static constexpr std::size_t kMaxObjects = 5000;  // 一张图
    static constexpr std::size_t kMaxPoints = 10000;  // 一个目标

    // 一张标过的图。text 是它在 COCO
    // 文件里的标注，存的时候算好：每次存只有一张图变了，别的不用重算。
    struct Image {
        int id = 0;
        ImageLabels labels;
        std::string text;
    };

    const std::vector<LabelClass>& classes() const { return classes_; }
    // 键是相对数据集 files/ 的路径，按路径排序。
    const std::map<std::string, Image>& images() const { return images_; }
    // 没标过时为空指针。
    const Image* find(const std::string& path) const;

    void set(const std::string& path, ImageLabels labels);
    void clear(const std::string& path) { images_.erase(path); }

    // 类别的版本；一张图的标注的版本，没标过的都一样。
    std::string classesRevision() const;
    std::string revision(const std::string& path) const;

    // 查 PUT labels 的正文。出错时返回 kInvalidArgument，*bad_object
    // 是第几个目标不对，不是哪个目标的 问题时为 -1。
    Status parseLabels(const Json& body, ImageLabels* out, int* bad_object) const;

    // 照 PUT classes 的正文换掉类别。*reason 为 "bad_class"（kInvalidArgument）或 "class_in_use"
    // （kFailedPrecondition），出错时什么都没变。*changes 是审计日志里写的。
    Status replaceClasses(const Json& body, Json* changes, std::string* reason);

    // 界面看的类别：{"id", "name", "objects"}。
    Json classesJson() const;

    // 存成 COCO JSON，读回来一样。
    std::string toCoco() const;
    // 读 COCO JSON：自己存的，或者检查数据集时写的统一格式。*own 为 true 时是自己存的。
    static Status fromCoco(const std::string& text, LabelDocument* out, bool* own);

private:
    std::vector<LabelClass> classes_;
    int next_class_id_ = 1;
    int next_image_id_ = 1;
    std::map<std::string, Image> images_;
};

// 一张图的目标，写法同 3.23。
Json objectsJson(const ImageLabels& labels);

}  // namespace station
}  // namespace oi
