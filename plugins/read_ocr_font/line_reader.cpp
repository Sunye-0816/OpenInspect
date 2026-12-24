// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "line_reader.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <opencv2/imgproc.hpp>
#include <utility>

#include "median.h"

namespace oi_read_ocr_font {
namespace {

// 分字按代价最小来选。一个字的代价是它的宽度乘不像的程度，加上下面这些（都以字高为单位）：
constexpr double kCutCost = 0.12;        // 从连着的地方切开一次
constexpr double kJoinCost = 0.02;       // 跨过一道空合成一个字
constexpr double kJoinCostPerGap = 0.1;  // 再乘这道空的宽度
// 再不像也按这么多算，不然一块脏东西会影响旁边的字怎么分。
constexpr double kMaxMismatch = 0.6;
// 没有字模可比时按这么不像算：只在有空的地方分开。
constexpr double kUnknownMismatch = 0.4;

constexpr double kMinCharWidth = 0.12;  // 切开的两刀至少隔这么宽
constexpr double kMaxCharWidth = 2.0;   // 没有字模时一个字最宽多少，都是相对字高
constexpr double kLowHeight = 0.73;     // 矮的小写字母一般是大写字母的这么高
constexpr double kLowInk = 0.35;        // 一列的墨不到这么高，可能是短横或者点
constexpr int kMaxAtomsPerChar = 8;

constexpr double kInfinite = std::numeric_limits<double>::infinity();

// 胖瘦差多少，正的表示 a 更胖。细长的字宽一两个像素，比例就差很多，所以加上一点再比。
double aspectDistance(double a, double b) { return std::log((a + 0.15) / (b + 0.15)); }

// 又扁又长的字（短横）反过来，差的是高的一两个像素。
double aspectError(double a, double b) {
    return std::min(std::abs(aspectDistance(a, b)), std::abs(aspectDistance(1.0 / a, 1.0 / b)));
}

// 差得比 free 多才扣，最多扣掉 0.6。
double discount(double error, double free, double slope) {
    return 1.0 - std::min(0.6, slope * std::max(0.0, error - free));
}

bool isOneOf(const std::string& c, const char* list) {
    return c.size() == 1 && std::string(list).find(c) != std::string::npos;
}

// 教字时还不知道这个字长什么样，先按种类估一个宽度（相对字高）。
double usualWidth(const std::string& c) {
    if (c.size() >= 3) return 1.0;  // 汉字
    if (isOneOf(c, ".,:;'!|")) return 0.15;
    if (isOneOf(c, "1Iijlt()[]/\\-")) return 0.35;
    return isOneOf(c, "WMmw") ? 0.85 : 0.65;
}

// 小写字母里矮的、有尾巴的，和不在行里站着的标点。
bool isLow(const std::string& c) { return isOneOf(c, "acegmnopqrsuvwxyz"); }
bool hasTail(const std::string& c) { return isOneOf(c, "gjpqy"); }
bool isMark(const std::string& c) { return isOneOf(c, ".,:;'\"`~-_=+*^<>"); }

}  // namespace

// 把这一行的连通块分成一块块。左右重叠一多半的是同一个字，例如 i 的点、冒号；
// 只叠一点的是挨得近的两个字，例如斜体、VW，分开。
void LineReader::findAtoms(const LineImage& line) {
    atoms_.clear();
    height_ = std::max(1.0, line.height());
    area_ = cv::Rect();
    for (const int part : line.parts) area_ |= line.boxes[static_cast<std::size_t>(part)];
    // 多留几个像素，笔画边上虚的地方也要。
    const int margin = 4;
    area_ = cv::Rect(area_.x - margin, area_.y - margin, area_.width + 2 * margin,
                     area_.height + 2 * margin) &
            cv::Rect(cv::Point(), line.ink.size());
    ink_ = line.ink(area_);
    owner_ = cv::Mat::zeros(area_.size(), CV_32S);

    struct Group {
        int x0, x1;
        std::vector<int> parts;
    };
    std::vector<Group> groups;
    for (const int part : line.parts) {
        const cv::Rect& box = line.boxes[static_cast<std::size_t>(part)];
        Group group{box.x, box.x + box.width, {part}};
        for (auto it = groups.begin(); it != groups.end();) {
            const int overlap = std::min(group.x1, it->x1) - std::max(group.x0, it->x0);
            const int narrower = std::min(group.x1 - group.x0, it->x1 - it->x0);
            if (2 * overlap <= narrower) {
                ++it;
                continue;
            }
            group.x0 = std::min(group.x0, it->x0);
            group.x1 = std::max(group.x1, it->x1);
            group.parts.insert(group.parts.end(), it->parts.begin(), it->parts.end());
            groups.erase(it);
            it = groups.begin();  // 变宽了，前面比过的也可能重叠了
        }
        groups.push_back(std::move(group));
    }
    std::sort(groups.begin(), groups.end(),
              [](const Group& a, const Group& b) { return a.x0 + a.x1 < b.x0 + b.x1; });
    for (const Group& group : groups) addAtoms(line, group.parts);
}

void LineReader::addAtoms(const LineImage& line, const std::vector<int>& parts) {
    cv::Rect box;
    for (const int part : parts) box |= line.boxes[static_cast<std::size_t>(part)];
    const auto own = [&](int x, int y) {
        const int label = line.labels.at<int>(y, x);
        return label > 0 && std::find(parts.begin(), parts.end(), label) != parts.end();
    };
    std::vector<int> columns(static_cast<std::size_t>(box.width), 0);
    for (int y = box.y; y < box.y + box.height; ++y) {
        for (int x = box.x; x < box.x + box.width; ++x) {
            if (own(x, y)) ++columns[static_cast<std::size_t>(x - box.x)];
        }
    }
    std::vector<int> edges = findCuts(columns);
    edges.insert(edges.begin(), 0);
    edges.push_back(box.width);
    for (std::size_t i = 0; i + 1 < edges.size(); ++i) {
        Atom atom;
        atom.cut = i > 0;
        atom.depth = i > 0 ? columns[static_cast<std::size_t>(edges[i])] / height_ : 0.0;
        const int owner = static_cast<int>(atoms_.size()) + 1;
        cv::Point low(box.x + box.width, box.y + box.height);
        cv::Point high(box.x, box.y);
        for (int y = box.y; y < box.y + box.height; ++y) {
            for (int x = box.x + edges[i]; x < box.x + edges[i + 1]; ++x) {
                if (!own(x, y)) continue;
                owner_.at<int>(y - area_.y, x - area_.x) = owner;
                low = {std::min(low.x, x), std::min(low.y, y)};
                high = {std::max(high.x, x + 1), std::max(high.y, y + 1)};
            }
        }
        atom.box = cv::Rect(low, high) - area_.tl();
        atoms_.push_back(atom);
    }
}

// 找一块墨里墨变少的地方，那里可能是两个字连上了。columns 是每列墨的像素数。
std::vector<int> LineReader::findCuts(const std::vector<int>& columns) const {
    const int width = static_cast<int>(columns.size());
    const auto count = [&](int x) { return columns[static_cast<std::size_t>(x)]; };
    const int reach = std::max(2, static_cast<int>(std::lround(0.5 * height_)));
    const int spacing = std::max(2, static_cast<int>(std::lround(kMinCharWidth * height_)));
    std::vector<std::pair<int, int>> cuts;  // 墨的像素数，位置
    for (int x = spacing; x <= width - spacing; ++x) {
        const int here = count(x);
        if (here > count(x - 1) || (x + 1 < width && here > count(x + 1))) continue;
        int left = 0;
        int right = 0;
        for (int k = 1; k <= reach; ++k) {
            if (x - k >= 0) left = std::max(left, count(x - k));
            if (x + k < width) right = std::max(right, count(x + k));
        }
        if (here > 0.8 * std::min(left, right)) continue;
        // 平的一段取中间。
        int end = x;
        while (end + 1 < width && count(end + 1) == here) ++end;
        cuts.emplace_back(here, (x + end) / 2);
        x = end;
    }
    // 短横、点挨着高的字时，墨不会先变少再变多，在从高到低的那一级上切。
    const double low = kLowInk * height_;
    for (int x = spacing; x + spacing <= width; ++x) {
        if ((count(x - 1) > low) == (count(x) > low)) continue;
        const int step = count(x) > low ? -1 : 1;
        const int first = step > 0 ? x : x - 1;
        bool flat = true;
        for (int k = 0; k < spacing && flat; ++k) flat = count(first + step * k) <= low;
        if (flat) cuts.emplace_back(count(first), x);
    }
    std::sort(cuts.begin(), cuts.end());
    std::vector<int> kept;
    for (const auto& [depth, x] : cuts) {
        const bool close = std::any_of(kept.begin(), kept.end(), [at = x, spacing](int other) {
            return std::abs(other - at) < spacing;
        });
        if (!close) kept.push_back(x);
    }
    std::sort(kept.begin(), kept.end());
    return kept;
}

// 只取这几块的墨，四周留 3 个像素。别的块、离得远的虚的地方都是 0，不然隔壁的笔画会混进来。
cv::Mat LineReader::takeInk(std::size_t first, std::size_t count, const cv::Rect& box) const {
    constexpr int kBorder = 3;
    const cv::Rect wide(box.x - kBorder, box.y - kBorder, box.width + 2 * kBorder,
                        box.height + 2 * kBorder);
    const cv::Rect inside = wide & cv::Rect(cv::Point(), ink_.size());
    const cv::Rect target = inside - wide.tl();
    cv::Mat own, near;
    cv::inRange(owner_(inside), static_cast<double>(first + 1), static_cast<double>(first + count),
                own);
    cv::dilate(own, near, cv::Mat(), cv::Point(-1, -1), 2,
               cv::BORDER_CONSTANT | cv::BORDER_ISOLATED, cv::Scalar(0));
    cv::Mat out = cv::Mat::zeros(wide.size(), CV_32F);
    cv::Mat view = out(target);
    ink_(inside).copyTo(view, near);
    cv::Mat others;
    cv::compare(owner_(inside), 0, others, cv::CMP_GT);
    view.setTo(0.0, others & ~own);
    return out;
}

void LineReader::makeCandidates(bool teaching) {
    double max_width = kMaxCharWidth;
    if (!teaching && font_ != nullptr && !font_->samples.empty()) {
        max_width = 0.6;
        for (const FontSample& s : font_->samples) {
            max_width = std::max(max_width, s.glyph.aspect * (s.glyph.bottom - s.glyph.top));
        }
        max_width *= 1.5;
    }
    max_atoms_ = std::min<std::size_t>(std::max<std::size_t>(1, atoms_.size()), kMaxAtomsPerChar);
    candidates_.assign(atoms_.size() * max_atoms_, {});
    for (std::size_t i = 0; i < atoms_.size(); ++i) {
        cv::Rect box;
        double ink_width = 0.0;
        double joins = 0.0;
        for (std::size_t n = 1; n <= max_atoms_ && i + n <= atoms_.size(); ++n) {
            const Atom& last = atoms_[i + n - 1];
            if (n > 1 && !last.cut) {
                const int gap = std::max(0, last.box.x - box.x - box.width);
                joins += kJoinCost + kJoinCostPerGap * gap / height_;
            }
            box |= last.box;
            if (n > 1 && box.width > max_width * height_) break;
            ink_width += last.box.width / height_;
            Candidate& c = candidates_[candidateIndex(i, n)];
            c.box = box;
            c.ink_width = ink_width;
            c.joins = joins;
            c.pixels = normalizeGlyph(takeInk(i, n, box), cv::Rect(3, 3, box.width, box.height));
            if (font_ == nullptr) continue;
            const GlyphFeature feature = describeGlyph(c.pixels, false);
            const double aspect = static_cast<double>(c.box.width) / c.box.height;
            c.shapes.reserve(font_->samples.size());
            for (const FontSample& s : font_->samples) {
                const bool possible = aspectError(aspect, s.glyph.aspect) < 0.9;
                c.shapes.push_back(possible ? compareShapes(feature, s.feature) : 0.0);
            }
        }
    }
}

LineReader::Match LineReader::bestMatch(const Candidate& candidate, const Frame& frame) const {
    Match best;
    const double aspect =
        static_cast<double>(candidate.box.width) / candidate.box.height / frame.width_factor;
    const double top = (candidate.box.y - frame.top) / frame.height;
    const double bottom = (candidate.box.y + candidate.box.height - frame.top) / frame.height;
    for (std::size_t i = 0; i < candidate.shapes.size(); ++i) {
        if (candidate.shapes[i] <= best.score) continue;
        const Glyph& glyph = font_->samples[i].glyph;
        const double off = std::max(std::abs(top - glyph.top), std::abs(bottom - glyph.bottom));
        const double score = candidate.shapes[i] *
                             discount(aspectError(aspect, glyph.aspect), 0.15, 1.0) *
                             discount(off, frame.tolerance, 1.5);
        if (score > best.score) best = {static_cast<int>(i), score};
    }
    return best;
}

void LineReader::matchAll(const Frame& frame) {
    for (Candidate& c : candidates_) {
        if (!c.box.empty()) c.match = bestMatch(c, frame);
    }
}

// 从左到右动态规划，返回选中的 candidates_ 下标。
std::vector<std::size_t> LineReader::split() const {
    const bool has_font = font_ != nullptr && !font_->samples.empty();
    std::vector<double> cost(atoms_.size() + 1, kInfinite);
    std::vector<std::size_t> from(atoms_.size() + 1, 0);
    cost[0] = 0.0;
    for (std::size_t i = 0; i < atoms_.size(); ++i) {
        if (cost[i] == kInfinite) continue;
        for (std::size_t n = 1; n <= max_atoms_ && i + n <= atoms_.size(); ++n) {
            const Candidate& c = candidates_[candidateIndex(i, n)];
            if (c.box.empty()) continue;
            const double mismatch =
                has_font ? std::min(kMaxMismatch, 1.0 - c.match.score) : kUnknownMismatch;
            const double total = cost[i] + c.ink_width * mismatch + c.joins +
                                 (atoms_[i].cut ? kCutCost + 0.2 * atoms_[i].depth : 0.0);
            if (total < cost[i + n]) {
                cost[i + n] = total;
                from[i + n] = i;
            }
        }
    }
    std::vector<std::size_t> chosen;
    for (std::size_t end = atoms_.size(); end > 0; end = from[end]) {
        chosen.push_back(candidateIndex(from[end], end - from[end]));
    }
    std::reverse(chosen.begin(), chosen.end());
    return chosen;
}

// 分成 expected 那么多个字：每个字的宽度像那个字，尽量在空的地方分。分不出来时返回空的。
std::vector<std::size_t> LineReader::splitInto(const std::vector<std::string>& expected) const {
    const std::size_t atoms = atoms_.size();
    const std::size_t chars = expected.size();
    if (chars == 0 || chars > atoms) return {};
    std::vector<double> usual;
    for (const std::string& c : expected) usual.push_back(usualWidth(c));

    const auto at = [atoms](std::size_t c, std::size_t a) { return c * (atoms + 1) + a; };
    std::vector<double> cost((chars + 1) * (atoms + 1), kInfinite);
    std::vector<std::size_t> from(cost.size(), 0);
    cost[at(0, 0)] = 0.0;
    for (std::size_t c = 0; c < chars; ++c) {
        for (std::size_t i = c; i < atoms; ++i) {
            if (cost[at(c, i)] == kInfinite) continue;
            for (std::size_t n = 1; n <= max_atoms_ && i + n <= atoms; ++n) {
                const Candidate& candidate = candidates_[candidateIndex(i, n)];
                if (candidate.box.empty()) continue;
                double mismatch =
                    0.3 * std::abs(aspectDistance(candidate.box.width / height_, usual[c]));
                // 已经教过这个字，就看像不像。
                double score = -1.0;
                for (std::size_t s = 0; s < candidate.shapes.size(); ++s) {
                    if (font_->samples[s].text == expected[c]) {
                        score = std::max(score, candidate.shapes[s]);
                    }
                }
                if (score >= 0.0) mismatch = std::min(mismatch, 1.0 - score);
                const double total = cost[at(c, i)] + mismatch + candidate.joins * 2.0 +
                                     (atoms_[i].cut ? kCutCost + atoms_[i].depth : 0.0);
                if (total < cost[at(c + 1, i + n)]) {
                    cost[at(c + 1, i + n)] = total;
                    from[at(c + 1, i + n)] = i;
                }
            }
        }
    }
    if (cost[at(chars, atoms)] == kInfinite) return {};
    std::vector<std::size_t> chosen;
    std::size_t end = atoms;
    for (std::size_t c = chars; c > 0; --c) {
        const std::size_t first = from[at(c, end)];
        chosen.push_back(candidateIndex(first, end - first));
        end = first;
    }
    std::reverse(chosen.begin(), chosen.end());
    return chosen;
}

void LineReader::frameFromLabels(const std::vector<std::string>& expected,
                                 const std::vector<std::size_t>& chosen, Frame* frame) const {
    std::vector<double> tall, low, base;
    for (std::size_t i = 0; i < chosen.size(); ++i) {
        const cv::Rect& box = candidates_[chosen[i]].box;
        if (isMark(expected[i])) continue;
        (isLow(expected[i]) ? low : tall).push_back(box.y);
        if (!hasTail(expected[i])) base.push_back(box.y + box.height);
    }
    if (base.empty()) return;
    const double bottom = medianOf(std::move(base));
    double top = 0.0;
    if (!tall.empty()) {
        top = medianOf(std::move(tall));
    } else if (!low.empty()) {
        top = bottom - (bottom - medianOf(std::move(low))) / kLowHeight;
    } else {
        return;
    }
    if (bottom - top < 0.3 * height_) return;
    frame->top = top;
    frame->height = bottom - top;
}

// 用读得有把握的字算出这一行的高低和胖瘦。字模记着每个字在行里的高低，一行全是小写字母时也对得上。
bool LineReader::fitFrame(const std::vector<std::size_t>& chosen, Frame* frame) const {
    struct Edge {
        double relative, y;
    };
    std::vector<Edge> edges;
    std::vector<double> widths;
    for (const std::size_t index : chosen) {
        const Candidate& c = candidates_[index];
        if (c.match.sample < 0 || c.match.score < 0.7) continue;
        const Glyph& glyph = font_->samples[static_cast<std::size_t>(c.match.sample)].glyph;
        if (glyph.bottom - glyph.top < 0.4) continue;  // 标点太小，不准
        edges.push_back({glyph.top, static_cast<double>(c.box.y)});
        edges.push_back({glyph.bottom, static_cast<double>(c.box.y + c.box.height)});
        if (glyph.aspect > 0.35) {
            widths.push_back(
                aspectDistance(static_cast<double>(c.box.width) / c.box.height, glyph.aspect));
        }
    }
    if (edges.size() < 4) return false;
    double top = 0.0;
    double height = 0.0;
    std::vector<Edge> used = edges;
    for (int pass = 0; pass < 2; ++pass) {
        double n = 0.0, sr = 0.0, sy = 0.0, srr = 0.0, sry = 0.0;
        for (const Edge& e : used) {
            n += 1.0;
            sr += e.relative;
            sy += e.y;
            srr += e.relative * e.relative;
            sry += e.relative * e.y;
        }
        const double determinant = n * srr - sr * sr;
        if (n < 4.0 || determinant < 1e-9) return false;
        height = (n * sry - sr * sy) / determinant;
        top = (sy - height * sr) / n;
        // 认错的字高低差得多，去掉再算一次。
        used.clear();
        for (const Edge& e : edges) {
            if (std::abs(e.y - top - height * e.relative) < 0.12 * height_) used.push_back(e);
        }
    }
    if (height < 0.6 * height_ || height > 1.8 * height_) return false;
    frame->top = top;
    frame->height = height;
    frame->tolerance = 0.12;
    if (widths.size() >= 3) {
        frame->width_factor = std::exp(std::clamp(medianOf(std::move(widths)), -0.4, 0.4));
    }
    return true;
}

void LineReader::markSpaces(std::vector<ReadChar>* chars) const {
    std::vector<double> pitches;
    const auto center = [](const ReadChar& c) { return c.box.x + c.box.width / 2.0; };
    const auto gap = [](const ReadChar& a, const ReadChar& b) {
        return static_cast<double>(b.box.x - a.box.x - a.box.width);
    };
    for (std::size_t i = 1; i < chars->size(); ++i) {
        const ReadChar& a = (*chars)[i - 1];
        const ReadChar& b = (*chars)[i];
        if (gap(a, b) < 0.45 * height_) pitches.push_back(center(b) - center(a));
    }
    // 等宽字体里 1 的两边很空，但是和隔壁字的中心距一样。
    const double pitch = pitches.size() >= 3 ? medianOf(std::move(pitches)) : 0.0;
    for (std::size_t i = 1; i < chars->size(); ++i) {
        const ReadChar& a = (*chars)[i - 1];
        ReadChar& b = (*chars)[i];
        const double empty = gap(a, b);
        b.space_before = empty > 0.9 * height_ ||
                         (empty > 0.33 * height_ && center(b) - center(a) > 1.2 * pitch);
    }
}

void LineReader::read(const LineImage& line, const std::vector<std::string>& expected,
                      std::vector<ReadChar>* out) {
    out->clear();
    if (line.parts.empty()) return;
    findAtoms(line);
    makeCandidates(!expected.empty());

    Frame frame;
    frame.top = line.top - area_.y;
    frame.height = height_;
    matchAll(frame);
    std::vector<std::size_t> chosen = splitInto(expected);
    const bool labelled = !chosen.empty();
    if (labelled) {
        frameFromLabels(expected, chosen, &frame);
    } else {
        chosen = split();
        if (fitFrame(chosen, &frame)) {
            matchAll(frame);
            chosen = split();
        }
    }
    for (std::size_t i = 0; i < chosen.size(); ++i) {
        const Candidate& c = candidates_[chosen[i]];
        ReadChar r;
        r.box = c.box + area_.tl();
        r.score = c.match.score;
        if (labelled) {
            r.text = expected[i];
            r.score = 1.0;
        } else if (c.match.sample >= 0) {
            r.text = font_->samples[static_cast<std::size_t>(c.match.sample)].text;
        }
        r.glyph.pixels = c.pixels;
        r.glyph.aspect = static_cast<double>(c.box.width) / c.box.height;
        r.glyph.top = (c.box.y - frame.top) / frame.height;
        r.glyph.bottom = (c.box.y + c.box.height - frame.top) / frame.height;
        out->push_back(std::move(r));
    }
    markSpaces(out);
}

}  // namespace oi_read_ocr_font
