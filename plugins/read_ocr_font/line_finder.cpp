// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "line_finder.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <opencv2/imgproc.hpp>
#include <utility>

#include "median.h"

namespace oi_read_ocr_font {
namespace {

// 笔画和背景的灰度至少差这么多，差得更少时当作没有字。
constexpr double kMinContrast = 10.0;
// 差得比背景自己的起伏大这么多倍，才可能是笔画。
constexpr double kNoiseFactor = 4.0;
constexpr double kMaxSkew = 6.0;
// 分字、比字模时把字缩放到大约这么高，像素。
constexpr double kWorkHeight = 40.0;

// 一张图里的连通块。
struct Parts {
    cv::Mat labels;
    std::vector<cv::Rect> boxes;
    std::vector<int> areas;  // 0 表示不要它
};

cv::Point2d centerOf(const cv::Rect& box) {
    return {box.x + (box.width - 1) / 2.0, box.y + (box.height - 1) / 2.0};
}

struct Row {
    double top = 0.0;
    double bottom = 0.0;
    std::vector<int> parts;
};

struct Histogram {
    long count[256] = {};

    explicit Histogram(const cv::Mat& bytes) {
        for (int y = 0; y < bytes.rows; ++y) {
            const auto* row = bytes.ptr<std::uint8_t>(y);
            for (int x = 0; x < bytes.cols; ++x) ++count[row[x]];
        }
    }
    // 在 first 以上（含）的像素里，有 fraction 这么多不超过返回值。没有像素时返回 0。
    int percentile(int first, double fraction) const {
        long total = 0;
        for (int i = first; i < 256; ++i) total += count[i];
        if (total == 0) return 0;
        long seen = 0;
        for (int i = first; i < 256; ++i) {
            seen += count[i];
            if (static_cast<double>(seen) >= fraction * static_cast<double>(total)) return i;
        }
        return 255;
    }
};

// 背景的亮度：window 见方里的中位数。笔画占不到一半，所以不受字影响。
cv::Mat estimateBackground(const cv::Mat& gray, int window) {
    // 在缩小的图上算就够了，快很多。
    const int factor = std::max(1, window / 16);
    cv::Mat small, background;
    const cv::Size size((gray.cols + factor - 1) / factor, (gray.rows + factor - 1) / factor);
    cv::resize(gray, small, size, 0, 0, cv::INTER_AREA);
    cv::medianBlur(small, small, std::max(3, window / factor) | 1);
    cv::resize(small, background, gray.size(), 0, 0, cv::INTER_LINEAR);
    return background;
}

// 每个地方附近 window 见方里最强的笔画有多强，CV_32F。
cv::Mat localPeak(const cv::Mat& stroke, double window) {
    // 每格留最大的，在缩小的图上算。
    const int factor = std::max(1, static_cast<int>(window / 16));
    cv::Mat small(
        cv::Size((stroke.cols + factor - 1) / factor, (stroke.rows + factor - 1) / factor), CV_8U,
        cv::Scalar(0));
    for (int y = 0; y < stroke.rows; ++y) {
        const auto* row = stroke.ptr<std::uint8_t>(y);
        auto* cells = small.ptr<std::uint8_t>(y / factor);
        for (int x = 0; x < stroke.cols; ++x) {
            cells[x / factor] = std::max(cells[x / factor], row[x]);
        }
    }
    const int size = std::max(3, static_cast<int>(window / factor)) | 1;
    cv::dilate(small, small, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(size, size)));
    cv::Mat out;
    small.convertTo(out, CV_32F);
    cv::blur(out, out, cv::Size(size, size), cv::Point(-1, -1), cv::BORDER_REPLICATE);
    cv::resize(out, out, stroke.size(), 0, 0, cv::INTER_LINEAR);
    return out;
}

double smoothing(double height) { return std::clamp(0.03 * height, 0.5, 3.0); }

// 分出笔画。height 是大概的字高，sigma 是先模糊多少来压噪声。*ink 是 0~1 的 CV_32F，*mask 是
// CV_8U。没有笔画时返回 false。
bool separateInk(const cv::Mat& source, bool dark, double height, double sigma, cv::Mat* smooth,
                 cv::Mat* ink, cv::Mat* mask) {
    cv::GaussianBlur(source, *smooth, cv::Size(), sigma, sigma, cv::BORDER_REPLICATE);
    const cv::Mat& gray = *smooth;
    const cv::Mat background =
        estimateBackground(gray, std::max(9, static_cast<int>(std::lround(2.0 * height))));
    cv::Mat stroke, opposite;
    cv::subtract(dark ? background : gray, dark ? gray : background, stroke);
    cv::subtract(dark ? gray : background, dark ? background : gray, opposite);
    // 反方向只有背景自己的起伏，没有字。68% 在一个标准差以内。
    const double noise = Histogram(opposite).percentile(1, 0.68);
    const int lowest =
        static_cast<int>(std::ceil(std::max(0.5 * kMinContrast, noise * kNoiseFactor)));
    const Histogram strokes(stroke);
    const double peak = strokes.percentile(std::min(255, lowest), 0.7);
    if (peak < kMinContrast) return false;
    // 灯光不匀时各处的反差不一样，按附近笔画的反差算。没有字的地方要兜底，不然噪声也放大成笔画。
    // 最强的地方（点阵字的拐角、点多的地方）比一般的笔画强，按整张图上两者的比例折回来。
    cv::Mat contrast = localPeak(stroke, 2.0 * height);
    contrast *= peak / std::max(1, strokes.percentile(std::min(255, lowest), 0.98));
    cv::max(contrast, std::max(0.3 * peak, std::min(peak, 2.0 * kNoiseFactor * noise)), contrast);
    stroke.convertTo(*ink, CV_32F);
    cv::divide(*ink, contrast, *ink);
    cv::min(*ink, 1.0, *ink);
    cv::Mat strong;
    cv::compare(*ink, 0.5, *mask, cv::CMP_GE);
    cv::compare(stroke, std::max(2.5 * noise, 0.5 * kMinContrast), strong, cv::CMP_GE);
    cv::bitwise_and(*mask, strong, *mask);
    return true;
}

void findParts(const cv::Mat& mask, Parts* page) {
    cv::Mat stats, centroids;
    const int count = cv::connectedComponentsWithStats(mask, page->labels, stats, centroids, 8);
    page->boxes.assign(static_cast<std::size_t>(count), {});
    page->areas.assign(static_cast<std::size_t>(count), 0);
    for (int i = 1; i < count; ++i) {
        const int* s = stats.ptr<int>(i);
        page->boxes[static_cast<std::size_t>(i)] = cv::Rect(
            s[cv::CC_STAT_LEFT], s[cv::CC_STAT_TOP], s[cv::CC_STAT_WIDTH], s[cv::CC_STAT_HEIGHT]);
        page->areas[static_cast<std::size_t>(i)] = s[cv::CC_STAT_AREA];
    }
}

// 是不是一条线、一个框：字的墨不会这么少；字连成一串时也很长，但是不会这么扁、这么满。
bool isRule(const cv::Rect& box, int area, double height) {
    const double fill = static_cast<double>(area) / box.area();
    if (fill < 0.1) return true;
    if (box.width <= 6 * height) return false;
    return box.height < 0.6 * height || box.width > 60 * height || fill > 0.8;
}

// 字高：各连通块高度的中位数，按高度的平方加权，这样很多小噪点不影响。没有够高的返回 0。
double typicalHeight(const Parts& page, const FinderOptions& options) {
    std::vector<int> heights;
    double total = 0.0;
    for (std::size_t i = 1; i < page.boxes.size(); ++i) {
        const cv::Rect& box = page.boxes[i];
        if (page.areas[i] == 0 || box.height < options.min_height) continue;
        if (options.max_height > 0.0 && box.height > options.max_height) continue;
        if (isRule(box, page.areas[i], box.height)) continue;
        heights.push_back(box.height);
        total += static_cast<double>(box.height) * box.height;
    }
    std::sort(heights.begin(), heights.end());
    double seen = 0.0;
    for (const int h : heights) {
        seen += static_cast<double>(h) * h;
        if (seen * 2.0 >= total) return h;
    }
    return 0.0;
}

bool isTall(const Parts& page, std::size_t part, double height) {
    const cv::Rect& box = page.boxes[part];
    return page.areas[part] > 0 && box.height >= 0.6 * height && box.height <= 1.8 * height &&
           !isRule(box, page.areas[part], height);
}

// 把连通块按行分开，从上到下。slope 是各行往下歪的斜率，算高低时先扣掉。
std::vector<Row> groupRows(const Parts& page, double height, double slope) {
    const auto shift = [&](const cv::Rect& box) { return slope * (box.x + box.width / 2.0); };
    const auto middle = [&](int part) {
        const cv::Rect& box = page.boxes[static_cast<std::size_t>(part)];
        return box.y + box.height / 2.0 - shift(box);
    };
    std::vector<int> tall;
    for (std::size_t i = 1; i < page.boxes.size(); ++i) {
        if (isTall(page, i, height)) tall.push_back(static_cast<int>(i));
    }
    std::sort(tall.begin(), tall.end(), [&](int a, int b) { return middle(a) < middle(b); });
    std::vector<Row> rows;
    for (std::size_t first = 0; first < tall.size();) {
        std::size_t last = first + 1;
        double sum = middle(tall[first]);
        while (last < tall.size() &&
               middle(tall[last]) - sum / static_cast<double>(last - first) < 0.5 * height) {
            sum += middle(tall[last++]);
        }
        std::vector<double> tops, bottoms;
        for (std::size_t i = first; i < last; ++i) {
            const cv::Rect& box = page.boxes[static_cast<std::size_t>(tall[i])];
            tops.push_back(box.y - shift(box));
            bottoms.push_back(box.y + box.height - shift(box));
        }
        Row row;
        row.top = medianOf(std::move(tops));
        row.bottom = medianOf(std::move(bottoms));
        rows.push_back(std::move(row));
        first = last;
    }
    // 每个连通块归到最近的一行；离得太远的、比字大得多的、很小的不要。
    for (std::size_t i = 1; i < page.boxes.size(); ++i) {
        const cv::Rect& box = page.boxes[i];
        if (box.height > 1.8 * height || page.areas[i] < 0.005 * height * height ||
            isRule(box, page.areas[i], height)) {
            continue;
        }
        const double center = middle(static_cast<int>(i));
        Row* best = nullptr;
        double best_distance = 0.0;
        for (Row& row : rows) {
            const double h = row.bottom - row.top;
            if (center < row.top - 0.25 * h || center > row.bottom + 0.3 * h) continue;
            const double distance = std::abs(center - (row.top + row.bottom) / 2.0);
            if (best == nullptr || distance < best_distance) {
                best = &row;
                best_distance = distance;
            }
        }
        if (best != nullptr) best->parts.push_back(static_cast<int>(i));
    }
    return rows;
}

// 各行一起往下歪的斜率，只看 ±kMaxSkew 以内。看不出来时返回 0。
double estimateSlope(const Parts& page, double height) {
    // 只看每个连通块的底边和顶边：字有高有矮，但是底边大多在一条线上。
    struct Mark {
        double x, y, weight;
    };
    std::vector<Mark> marks;
    double left = 1e9;
    double right = -1e9;
    for (std::size_t i = 1; i < page.boxes.size(); ++i) {
        const cv::Rect& box = page.boxes[i];
        if (!isTall(page, i, height) || box.width > 3 * height) continue;
        const double x = box.x + box.width / 2.0;
        marks.push_back({x, static_cast<double>(box.y + box.height), 2.0});
        marks.push_back({x, static_cast<double>(box.y), 1.0});
        left = std::min(left, x);
        right = std::max(right, x);
    }
    if (marks.size() < 6 || marks.size() > 4000 || right - left < 3.0 * height) return 0.0;
    // 歪得对时，同一行的底边落在一起：两两差得近的越多越好。
    const double width = std::max(1.0, 0.06 * height);
    std::vector<std::pair<double, double>> offsets(marks.size());
    const auto score = [&](double angle_deg) {
        const double slope = std::tan(angle_deg * CV_PI / 180.0);
        for (std::size_t i = 0; i < marks.size(); ++i) {
            offsets[i] = {marks[i].y - slope * marks[i].x, marks[i].weight};
        }
        std::sort(offsets.begin(), offsets.end());
        double sum = 0.0;
        for (std::size_t i = 0; i < offsets.size(); ++i) {
            for (std::size_t j = i + 1; j < offsets.size(); ++j) {
                const double d = (offsets[j].first - offsets[i].first) / width;
                if (d > 3.0) break;
                sum += offsets[i].second * offsets[j].second * std::exp(-0.5 * d * d);
            }
        }
        return sum;
    };
    double best = 0.0;
    double best_score = score(0.0) * 1.02;  // 差不多时不转
    const auto search = [&](double center, double reach, double step) {
        const int steps = static_cast<int>(std::lround(reach / step));
        for (int k = -steps; k <= steps; ++k) {
            const double s = score(center + k * step);
            if (s > best_score) {
                best_score = s;
                best = center + k * step;
            }
        }
    };
    search(0.0, kMaxSkew, 0.5);
    search(best, 0.5, 0.1);
    return std::tan(best * CV_PI / 180.0);
}

}  // namespace

bool inkIsDark(const cv::Mat& gray) {
    cv::Mat bright;
    cv::threshold(gray, bright, 0, 255, cv::THRESH_BINARY | cv::THRESH_OTSU);
    return cv::countNonZero(bright) * 2 >= static_cast<int>(gray.total());
}

std::vector<LinePlace> findLines(const cv::Mat& gray, bool dark, const FinderOptions& options) {
    // 不知道字有多高，先用大的窗口估一个，再按它算。
    double height = std::clamp(std::min(gray.cols, gray.rows) / 2.0, 12.0, 80.0);
    Parts page;
    cv::Mat smooth, ink, mask;
    for (int pass = 0; pass < 3; ++pass) {
        // 第一遍的字高是猜的，按它模糊会把小字糊成一片。
        const double sigma = pass == 0 ? 0.8 : smoothing(height);
        if (!separateInk(gray, dark, height, sigma, &smooth, &ink, &mask)) return {};
        findParts(mask, &page);
        for (std::size_t i = 1; i < page.boxes.size(); ++i) {
            if (!options.inside.contains(centerOf(page.boxes[i]))) page.areas[i] = 0;
        }
        const double found = typicalHeight(page, options);
        if (found <= 0.0) return {};
        const bool same = pass > 0 && std::abs(found - height) < 0.2 * height;
        height = found;
        if (same) break;
    }
    const double slope = estimateSlope(page, height);
    std::vector<LinePlace> lines;
    for (const Row& row : groupRows(page, height, slope)) {
        if (row.parts.empty()) continue;
        cv::Rect all;
        for (const int part : row.parts) all |= page.boxes[static_cast<std::size_t>(part)];
        LinePlace place;
        const double x = all.x + (all.width - 1) / 2.0;
        place.center = {x, (row.top + row.bottom - 1.0) / 2.0 + slope * x};
        place.right = cv::Point2d(1.0, slope) * (1.0 / std::hypot(1.0, slope));
        place.width = all.width * std::hypot(1.0, slope);
        place.text_height = row.bottom - row.top;
        lines.push_back(place);
    }
    return lines;
}

bool takeLine(const cv::Mat& gray, bool dark, const FinderOptions& options, const LinePlace& place,
              LineImage* line) {
    line->parts.clear();
    line->scale = kWorkHeight / place.text_height;
    if (line->scale > 0.75 && line->scale < 1.5) line->scale = 1.0;
    const double scale = line->scale;
    const double height = place.text_height * scale;
    // 四周多留一个字高，背景才估得准。
    const cv::Size size(static_cast<int>(std::lround(place.width * scale + 2.0 * height)),
                        static_cast<int>(std::lround(3.0 * height)));
    line->right = place.right;
    line->origin = cv::Point2d();
    line->origin = place.center - line->toSource({(size.width - 1) / 2.0, (size.height - 1) / 2.0});
    const cv::Matx23d map(line->right.x / scale, -line->right.y / scale, line->origin.x,
                          line->right.y / scale, line->right.x / scale, line->origin.y);
    cv::Mat straight, smooth, mask;
    // 缩小时每个像素取一片的平均，免得漏掉细笔画。
    const int shrink = std::max(1, static_cast<int>(std::lround(1.0 / scale)));
    cv::Mat source = gray;
    if (shrink > 1) cv::blur(gray, source, cv::Size(shrink, shrink));
    cv::warpAffine(source, straight, map, size,
                   (scale > 1.0 ? cv::INTER_CUBIC : cv::INTER_LINEAR) | cv::WARP_INVERSE_MAP,
                   cv::BORDER_REPLICATE);
    if (!separateInk(straight, dark, height, smoothing(height), &smooth, &line->ink, &mask))
        return false;
    Parts page;
    findParts(mask, &page);
    for (std::size_t i = 1; i < page.boxes.size(); ++i) {
        if (!options.inside.contains(line->toSource(centerOf(page.boxes[i])))) page.areas[i] = 0;
    }
    // 上下的行也可能进来了，取中间那一行。
    const std::vector<Row> rows = groupRows(page, height, 0.0);
    const Row* middle = nullptr;
    const auto distance = [&](const Row& row) {
        return std::abs((row.top + row.bottom - size.height) / 2.0);
    };
    for (const Row& row : rows) {
        if (middle == nullptr || distance(row) < distance(*middle)) middle = &row;
    }
    if (middle == nullptr || distance(*middle) > 0.5 * height) return false;
    line->top = middle->top;
    line->bottom = middle->bottom;
    line->parts = middle->parts;
    line->labels = page.labels;
    line->boxes = std::move(page.boxes);
    return !line->parts.empty();
}

}  // namespace oi_read_ocr_font
