// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 把一行字分成一个个字，和字模比，读出内容。
#pragma once

#include <opencv2/core.hpp>
#include <string>
#include <vector>

#include "line_finder.h"
#include "ocr_font.h"

namespace oi_read_ocr_font {

struct ReadChar {
    std::string text;    // 最像的字；没有字模时是空的
    double score = 0.0;  // 和字模有多像，0~1
    cv::Rect box;        // LineImage 的像素
    Glyph glyph;
    bool space_before = false;
};

class LineReader {
public:
    // font 要比 LineReader 活得久。
    void setFont(const OcrFont* font) { font_ = font; }

    // expected 是这一行应该有的字（不含空格），教字时用：按它分成这么多个字，标上它的字。
    // 分不出这么多个时照样按图上看到的分。
    void read(const LineImage& line, const std::vector<std::string>& expected,
              std::vector<ReadChar>* out);

private:
    // 一块墨：一个或几个左右重叠的连通块，或者从连着的地方切开的一段。
    struct Atom {
        cv::Rect box;
        bool cut = false;    // 和前一块是从连着的地方切开的
        double depth = 0.0;  // 切开的地方墨有多高 ÷ 字高
    };
    struct Match {
        int sample = -1;
        double score = 0.0;
    };
    // 相邻几块合成的一个字。
    struct Candidate {
        cv::Rect box;
        double ink_width = 0.0;      // 各块的宽度加起来 ÷ 字高
        double joins = 0.0;          // 合到一起的代价：跨过的空
        cv::Mat pixels;              // 归一化的小图
        std::vector<double> shapes;  // 和每个字模的形状有多像
        Match match;
    };
    // 这一行的坐标：y = top + height * 相对高低；width_factor 是这一行的字比字模宽多少倍。
    struct Frame {
        double top = 0.0;
        double height = 1.0;
        double width_factor = 1.0;
        double tolerance = 0.3;  // 高低差多少以内不扣分
    };

    void findAtoms(const LineImage& line);
    std::vector<int> findCuts(const std::vector<int>& columns) const;
    void addAtoms(const LineImage& line, const std::vector<int>& parts);
    cv::Mat takeInk(std::size_t first, std::size_t count, const cv::Rect& box) const;
    void makeCandidates(bool teaching);
    Match bestMatch(const Candidate& candidate, const Frame& frame) const;
    void matchAll(const Frame& frame);
    std::vector<std::size_t> split() const;
    std::vector<std::size_t> splitInto(const std::vector<std::string>& expected) const;
    // 教字时知道每个字是什么，按它们该有的高低定这一行的高低。
    void frameFromLabels(const std::vector<std::string>& expected,
                         const std::vector<std::size_t>& chosen, Frame* frame) const;
    bool fitFrame(const std::vector<std::size_t>& chosen, Frame* frame) const;
    void markSpaces(std::vector<ReadChar>* chars) const;

    std::size_t candidateIndex(std::size_t first, std::size_t count) const {
        return first * max_atoms_ + count - 1;
    }

    const OcrFont* font_ = nullptr;
    double height_ = 0.0;
    cv::Rect area_;  // 这一行在 LineImage 里的范围，下面的图和坐标都相对它
    cv::Mat ink_;
    cv::Mat owner_;  // CV_32S，每个像素属于第几块（从 1 起），0 是背景
    std::vector<Atom> atoms_;
    std::size_t max_atoms_ = 1;  // 一个字最多由几块组成
    // atoms_.size() × max_atoms_，用 candidateIndex 取；box 是空的表示不可能是一个字。
    std::vector<Candidate> candidates_;
};

}  // namespace oi_read_ocr_font
