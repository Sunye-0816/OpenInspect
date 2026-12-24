// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "code_reader.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <iterator>
#include <locale>
#include <opencv2/imgproc.hpp>
#include <sstream>
#include <utility>

#include "ReadBarcode.h"
#include "ean_check.h"
#include "stripes.h"

namespace oi {
namespace code {
namespace {

using ZXing::BarcodeFormat;
using Clock = std::chrono::steady_clock;

struct SymbologyDef {
    unsigned bit;
    BarcodeFormat format;
};
// 顺序同 Symbology 的位。
constexpr SymbologyDef kSymbologies[] = {
    {kQrCode, BarcodeFormat::QRCode},   {kDataMatrix, BarcodeFormat::DataMatrix},
    {kCode128, BarcodeFormat::Code128}, {kCode39, BarcodeFormat::Code39},
    {kEanUpc, BarcodeFormat::EANUPC},   {kCode93, BarcodeFormat::Code93},
    {kItf, BarcodeFormat::ITF},         {kCodabar, BarcodeFormat::Codabar},
    {kPdf417, BarcodeFormat::PDF417},   {kAztec, BarcodeFormat::Aztec},
    {kDataBar, BarcodeFormat::DataBar},
};

// 标准档里放大后超过这么多像素的块不放大：一次要几百毫秒，留给尽力档。
constexpr double kMaxEnlarged = 8e6;

constexpr int kEanUpcId = 4;
static_assert(kEanUpc == 1u << kEanUpcId, "kEanUpcId must match kEanUpc");

std::string symbologyName(BarcodeFormat format) {
    switch (format) {
        case BarcodeFormat::QRCodeModel1:
        case BarcodeFormat::QRCodeModel2:
            return "QRCode";
        case BarcodeFormat::Code39Std:
        case BarcodeFormat::Code39Ext:
            return "Code39";
        case BarcodeFormat::AztecCode:
            return "Aztec";
        default:
            return std::string(ZXing::EnumName(format));
    }
}

int classIdOf(BarcodeFormat format) {
    const BarcodeFormat symbology = ZXing::Symbology(format);
    for (std::size_t i = 0; i < std::size(kSymbologies); ++i) {
        if (kSymbologies[i].format == symbology) return static_cast<int>(i);
    }
    return -1;
}

float qualityOf(const ZXing::Barcode& barcode) {
    std::istringstream is(barcode.extra(ZXing::BarcodeExtra::UEC));
    is.imbue(std::locale::classic());
    double v = 1.0;
    if (!(is >> v)) return 1.0f;
    return static_cast<float>(std::clamp(v, 0.0, 1.0));
}

// 处理过的图上的点 (u, v) 对应原图的 m * (u, v, 1)。
using Affine = cv::Matx23d;
const Affine kIdentity(1, 0, 0, 0, 1, 0);

cv::Point2d apply(const Affine& m, const cv::Point2d& p) {
    return {m(0, 0) * p.x + m(0, 1) * p.y + m(0, 2), m(1, 0) * p.x + m(1, 1) * p.y + m(1, 2)};
}

// 从 origin 截出、再放大 scale 倍的图：像素中心为整数，所以有半个像素的偏移。
Affine cropScale(const cv::Point& origin, double scale) {
    const double k = 1.0 / scale;
    return {k, 0, origin.x + 0.5 * k - 0.5, 0, k, origin.y + 0.5 * k - 0.5};
}

cv::Point2d center(const cv::Point2d (&c)[4]) { return (c[0] + c[1] + c[2] + c[3]) * 0.25; }

double extent(const cv::Point2d (&c)[4]) {
    return std::max(cv::norm(c[2] - c[0]), cv::norm(c[3] - c[1]));
}

// p 在四个角围成的范围里。一维码没对上条纹时四个角是一条线，离中心很近的也算。
bool covers(const cv::Point2d (&c)[4], const cv::Point2d& p) {
    std::vector<cv::Point2f> quad;
    for (const cv::Point2d& corner : c) quad.emplace_back(corner);
    return cv::pointPolygonTest(quad, cv::Point2f(p), false) >= 0.0 ||
           cv::norm(center(c) - p) < 0.05 * extent(c);
}

// 一种处理办法：缩放，再模糊，再下面几样里的一样。
struct Step {
    double scale;
    double smooth;  // 高斯模糊的 sigma，像素（缩放以后的），0 不做
    enum { kNone, kSharpen, kEven, kGrowDark, kGrowLight } extra = kNone;
    double size = 0.0;  // kSharpen 的 sigma；kEven 的窗口；kGrow* 的核
};

// 按合成图上单独一步能读出多少、多快排的（docs/tasks/036-read-code.md 的“实测”）。
// 点阵码的点是分开的，模糊或者胀大到连起来才找得到边。该模糊多少和点距有关，点距不知道，
// 所以在几种缩放的图上各试一两档。
const std::vector<Step> kStandardSteps = {
    // 大的码和有纹理的底；小的码
    {0.5, 0.0},
    {2.0, 0.0},
    // 点阵码
    {0.5, 1.4},
    {0.25, 1.6},
    // 对比度低
    {2.0, 1.6, Step::kEven, 120.0},
    // 点阵码的其它几档
    {0.125, 1.4},
    {0.5, 1.0},
    {0.25, 1.2},
    {0.5, 1.2, Step::kGrowLight, 5.0},
    {0.5, 1.2, Step::kGrowDark, 5.0},
    // 拍糊了
    {1.0, 0.0, Step::kSharpen, 2.0},
    {2.0, 0.0, Step::kSharpen, 4.0},
};
const std::vector<Step> kThoroughSteps = {
    {0.5, 1.8},
    {0.25, 1.9},
    {0.25, 0.8},
    {0.5, 2.2},
    {0.5, 0.6, Step::kGrowDark, 3.0},
    {0.5, 0.6, Step::kGrowLight, 3.0},
    {0.25, 0.8, Step::kGrowDark, 3.0},
    {0.25, 0.8, Step::kGrowLight, 3.0},
    {1.0, 1.0, Step::kEven, 60.0},
    {3.0, 0.0},
    {3.0, 2.1, Step::kEven, 180.0},
    {3.0, 0.0, Step::kSharpen, 6.0},
    {3.0, 2.1, Step::kSharpen, 9.0},
    {2.0, 1.4, Step::kSharpen, 6.0},
};

// 二维码在哪几块里（findBusy）：最多找几轮；后几轮里，灰度变化要有底纹（中位数）的这么多倍。
constexpr int kBusyRounds = 3;
constexpr double kOverTexture = 6.0;

class Reader {
public:
    Reader(const cv::Mat& gray, const Options& options)
        : gray_(gray), options_(options), start_(Clock::now()) {}

    std::vector<Result> run() {
        const unsigned linear = options_.symbologies & kLinear;
        const unsigned matrix = options_.symbologies & ~kLinear;
        addAll(decode(gray_, options_.symbologies, kIdentity));
        if (linear != 0 && more()) readLinear(linear, 1, 1);
        if (options_.effort != Effort::kFast) {
            // 有纹理的底上会找出很多假的条纹，放大了读很慢，所以排在二维码后面。
            if (matrix != 0 && more()) readMatrix(matrix, kStandardSteps);
            if (linear != 0 && more()) readLinear(linear, 2, 3);
        }
        if (matrix != 0 && more() && options_.effort == Effort::kThorough) {
            readMatrix(matrix, kThoroughSteps);
        }
        return std::move(results_);
    }

private:
    bool full() const { return static_cast<int>(results_.size()) >= options_.max_codes; }
    bool more() const {
        if (full()) return false;
        if (options_.timeout_ms <= 0) return true;
        return Clock::now() - start_ < std::chrono::milliseconds(options_.timeout_ms);
    }

    // 用 ZXing 读一遍 image。stripes 不为空时 image 是转正的条码。
    std::vector<Result> decode(const cv::Mat& image, unsigned symbologies, const Affine& to_source,
                               const Stripes* stripes = nullptr) {
        try {
            return decodeOnce(image, symbologies, to_source, stripes);
        } catch (const std::exception&) {
            // 噪声让某一种码制的解码抛了异常，这一遍全丢了：一种一种地再读，只丢出错的那一种。
        }
        std::vector<Result> all;
        for (const auto& def : kSymbologies) {
            if ((symbologies & def.bit) == 0) continue;
            try {
                auto some = decodeOnce(image, def.bit, to_source, stripes);
                std::move(some.begin(), some.end(), std::back_inserter(all));
            } catch (const std::exception&) {
            }
        }
        return all;
    }

    std::vector<Result> decodeOnce(const cv::Mat& image, unsigned symbologies,
                                   const Affine& to_source, const Stripes* stripes) {
        std::vector<Result> results;
        if (image.cols < 8 || image.rows < 1 || symbologies == 0) return results;
        std::vector<BarcodeFormat> formats;
        for (const auto& def : kSymbologies) {
            if ((symbologies & def.bit) == 0) continue;
            // 只按标准的 Code 39 读。不指明的话，正好 6 位的内容约有十分之一会被 ZXing 换算成
            // 意大利药品码，带 $ % / + 的内容（如 P/N12）会当作全 ASCII 换成别的字符。
            formats.push_back(def.bit == kCode39 ? BarcodeFormat::Code39Std : def.format);
        }
        ZXing::ReaderOptions o;
        o.formats(ZXing::BarcodeFormats(std::move(formats)));
        o.maxNumberOfSymbols(static_cast<std::uint8_t>(std::clamp(options_.max_codes, 1, 255)));
        o.validateOptionalChecksum(options_.check_digit);
        // 一维码的校验弱（Code 128 约百分之一的错码能通过），要几条扫描线读得一样才算。
        o.minLineCount(4);
        o.tryRotate(stripes == nullptr);
        switch (options_.text_style) {
            case TextStyle::kReadable:
                o.textMode(ZXing::TextMode::HRI);
                break;
            case TextStyle::kRaw:
                o.textMode(ZXing::TextMode::Plain);
                break;
            case TextStyle::kEscaped:
                o.textMode(ZXing::TextMode::Escaped);
                break;
            case TextStyle::kHex:
                o.textMode(ZXing::TextMode::Hex);
                break;
        }
        const ZXing::ImageView view(image.data, image.cols, image.rows, ZXing::ImageFormat::Lum,
                                    static_cast<int>(image.step[0]));
        for (const auto& barcode : ZXing::ReadBarcodes(view, o)) {
            Result r;
            r.class_id = classIdOf(barcode.format());
            if (!barcode.isValid() || r.class_id < 0) continue;
            r.symbology = symbologyName(barcode.format());
            r.text = barcode.text();
            r.quality = qualityOf(barcode);
            const auto& pos = barcode.position();
            cv::Point2d corners[4];
            for (int i = 0; i < 4; ++i) {
                corners[i] = {static_cast<double>(pos[i].x), static_cast<double>(pos[i].y)};
                r.corners[i] = apply(to_source, corners[i]);
            }
            if (r.class_id == kEanUpcId) {
                const bool upce = barcode.format() == BarcodeFormat::UPCE;
                const std::string digits = upce ? barcode.extra(ZXing::BarcodeExtra::UPCE)
                                                : barcode.text(ZXing::TextMode::Plain);
                if (!looksLikeEan(image, corners, digits, upce)) continue;
            }
            const unsigned bit = 1u << r.class_id;
            // ITF 没有校验，条纹、纹理上常能读出两位、四位的假码。实际用的（箱码等）都在六位以上。
            if (r.text.empty() || (bit == kItf && r.text.size() < 6)) continue;
            // ITF 没有校验；EAN-8 和 UPC-E 很短，斜着扫过长码的一段，偶尔也能凑出来。
            const bool may_be_part = bit == kItf || barcode.format() == BarcodeFormat::EAN8 ||
                                     barcode.format() == BarcodeFormat::UPCE;
            if ((bit & kLinear) != 0 && !alignToStripes(r, may_be_part, stripes)) continue;
            results.push_back(std::move(r));
        }
        return results;
    }

    void add(Result r) {
        if (!isKnown(r) && !full()) results_.push_back(std::move(r));
    }
    void addAll(std::vector<Result> results) {
        for (Result& r : results) add(std::move(r));
    }

    // 同一个码换个办法又读到一次。标签上几条一维码常常上下挨着，所以看范围，不看中心离得多近。
    bool isKnown(const Result& r) const {
        return std::any_of(results_.begin(), results_.end(), [&](const Result& known) {
            return covers(known.corners, center(r.corners)) ||
                   covers(r.corners, center(known.corners));
        });
    }

    bool isCovered(const cv::Point2d& p) const {
        return std::any_of(results_.begin(), results_.end(),
                           [&](const Result& known) { return covers(known.corners, p); });
    }

    // ---- 一维码 ----

    // 找条纹要算整张图的梯度，用到时才算，只算一次。
    const std::vector<Stripes>& stripes() {
        if (!stripes_ready_) {
            stripes_ = findStripes(gray_, options_.effort == Effort::kFast ? 4 : 12);
            stripes_ready_ = true;
        }
        return stripes_;
    }

    // 扫描线只给出左右两端，而且可能是斜着穿过去的：四个角按条纹的方向和高度定。
    // may_be_part 表示这种码可能是从别的码中间读出来的。返回 false 表示这个结果不能要。
    bool alignToStripes(Result& r, bool may_be_part, const Stripes* known) {
        Stripes found;
        const Stripes* hit = known;
        if (hit == nullptr) {
            // 标签的边也会连成条纹：选长度和读出来的最接近的。
            double best = 0.0;
            for (const Stripes& s : stripes()) {
                if (!s.contains(center(r.corners))) continue;
                const cv::Point2d scan = r.corners[1] - r.corners[0];
                const double width = std::abs(scan.dot(s.u()));
                if (width < 0.5 * cv::norm(scan)) continue;  // 几乎顺着条走，读的不是这一块
                const double match = std::min(width, s.length) / std::max(width, s.length);
                if (match <= best) continue;
                best = match;
                found = s;
            }
            if (best > 0.0) hit = &found;
        }
        // 扫描线只穿过一段也能读出“对”的短码：找不到条纹、外面还有条的都不要。
        if (hit == nullptr) return !may_be_part;
        const cv::Point2d u = hit->u(), v = hit->v();
        const double left = 0.5 * (r.corners[0] + r.corners[3]).dot(u);
        const double right = 0.5 * (r.corners[1] + r.corners[2]).dot(u);
        if (may_be_part &&
            hasBarsOutside(gray_, *hit, std::min(left, right), std::max(left, right))) {
            return false;
        }
        const Stripes s = refineHeight(gray_, *hit, center(r.corners));
        const cv::Point2d up = v * (left <= right ? -0.5 * s.height : 0.5 * s.height);
        const cv::Point2d middle = v * s.center.dot(v);
        r.corners[0] = u * left + middle + up;
        r.corners[1] = u * right + middle + up;
        r.corners[2] = u * right + middle - up;
        r.corners[3] = u * left + middle - up;
        return true;
    }

    void readLinear(unsigned symbologies, int first_scale, int last_scale) {
        seen_.resize(stripes().size());
        for (std::size_t i = 0; i < stripes_.size(); ++i) {
            for (int scale = first_scale; scale <= last_scale; ++scale) {
                if (!more()) return;
                if (isCovered(stripes_[i].center)) break;
                if (!readStripes(stripes_[i], symbologies, scale, &seen_[i])) break;
            }
        }
    }

    // 同一段条纹换着办法读，两种办法读出一样的内容才算：图像处理过以后，几条扫描线一样已经说明不了什么。
    // seen 是这一段以前读出过的。返回 false 表示不用再放大了读。
    bool readStripes(const Stripes& s, unsigned symbologies, int scale, std::vector<Result>* seen) {
        const auto agreed = [&](const cv::Mat& upright, const Affine& to_source) {
            bool any = false;
            for (Result& r : decode(upright, symbologies, to_source, &s)) {
                const bool again = std::any_of(seen->begin(), seen->end(), [&](const Result& old) {
                    return old.class_id == r.class_id && old.text == r.text;
                });
                any = any || again;
                if (again) {
                    add(std::move(r));
                } else {
                    seen->push_back(std::move(r));
                }
            }
            return any || !more();
        };
        // 两头多截一点，留出空白区；放大后窄条不到 2 像素的也读得到。
        const double margin = std::max(24.0, 0.12 * s.length);
        if (scale > 1 && (s.length + 2 * margin) * scale > 4096) return false;
        Affine to_source;
        const cv::Mat upright = cropStripes(gray_, s, margin, scale, to_source);
        if (!looksLikeBars(upright)) return false;
        if (agreed(upright, to_source)) return false;
        // 沿着条的方向取平均，压掉噪声；再锐化，救回拍糊的窄条。对比度低的多平均几行。
        cv::Mat averaged, sharp, smoother;
        cv::blur(upright, averaged, {1, std::max(3, upright.rows / 6) | 1});
        if (agreed(stretchStripes(averaged, margin * scale), to_source)) return false;
        sharpen(averaged, sharp, 1.2 * scale, 3.0);
        if (agreed(stretchStripes(sharp, margin * scale), to_source)) return false;
        cv::blur(upright, smoother, {1, std::max(3, upright.rows / 2) | 1});
        return !agreed(stretchStripes(smoother, margin * scale), to_source);
    }

    // ---- 二维码 ----

    static void sharpen(const cv::Mat& src, cv::Mat& dst, double sigma, double amount) {
        cv::Mat soft;
        cv::GaussianBlur(src, soft, {0, 0}, sigma);
        cv::addWeighted(src, 1.0 + amount, soft, -amount, 0.0, dst);
    }

    static cv::Mat process(const cv::Mat& src, const Step& step) {
        cv::Mat image, next;
        if (step.scale == 1.0) {
            image = src;  // 下面每一步都写到新的图里，不会改到 src
        } else {
            cv::resize(src, image, {}, step.scale, step.scale,
                       step.scale < 1.0 ? cv::INTER_AREA : cv::INTER_CUBIC);
        }
        if (step.extra == Step::kGrowDark || step.extra == Step::kGrowLight) {
            // 点阵码：把每个点胀大，连成一片。
            const int k = static_cast<int>(step.size);
            const cv::Mat kernel = cv::getStructuringElement(cv::MORPH_ELLIPSE, {k, k});
            cv::GaussianBlur(image, next, {0, 0}, 0.7);
            cv::morphologyEx(next, image,
                             step.extra == Step::kGrowDark ? cv::MORPH_ERODE : cv::MORPH_DILATE,
                             kernel);
            next = cv::Mat();
        }
        if (step.smooth > 0.0) {
            cv::GaussianBlur(image, next, {0, 0}, step.smooth);
            image = next;
            next = cv::Mat();
        }
        if (step.extra == Step::kSharpen) {
            sharpen(image, next, step.size, 3.0);
            image = next;
        } else if (step.extra == Step::kEven) {
            image = evenContrast(image, static_cast<int>(step.size) | 1);
        }
        return image;
    }

    // 每个地方减去附近的平均、除以附近的标准差：对比度低的码也变得黑白分明。
    static cv::Mat evenContrast(const cv::Mat& src, int window) {
        cv::Mat f, mean, square, variance, out;
        src.convertTo(f, CV_32F);
        cv::blur(f, mean, {window, window});
        f -= mean;
        cv::multiply(f, f, square);
        cv::blur(square, variance, {window, window});
        variance += 4.0;
        cv::sqrt(variance, variance);
        cv::divide(f, variance, f);
        f.convertTo(out, CV_8U, 60.0, 128.0);
        return out;
    }

    void readMatrix(unsigned symbologies, const std::vector<Step>& steps) {
        if (regions_.empty()) regions_ = findBusy(255.0);
        for (const Step& step : steps) readRegions(regions_, step, symbologies);
        if (options_.effort != Effort::kThorough || &steps != &kThoroughSteps) return;
        // 图上别处黑白分明时，对比度低的码上面没找到：放低要求再来一遍。
        const std::vector<cv::Rect> faint = findBusy(6.0);
        for (const Step& step : kStandardSteps) readRegions(faint, step, symbologies);
    }

    void readRegions(const std::vector<cv::Rect>& regions, const Step& step, unsigned symbologies) {
        for (const cv::Rect& r : regions) {
            if (!more()) return;
            if (std::min(r.width, r.height) * step.scale < 8.0) continue;  // 缩得什么都看不出
            if (isDone(r)) continue;
            if (options_.effort != Effort::kThorough &&
                r.area() * step.scale * step.scale > kMaxEnlarged && step.scale > 1.0) {
                continue;
            }
            addAll(decode(process(gray_(r), step), symbologies, cropScale(r.tl(), step.scale)));
        }
    }

    // 这一块里的码已经读到了：一块里可能不止一个码，块比读到的码大得多时接着找。
    bool isDone(const cv::Rect& r) const {
        const cv::Point2d middle(r.x + 0.5 * r.width, r.y + 0.5 * r.height);
        return std::any_of(results_.begin(), results_.end(), [&](const Result& known) {
            return covers(known.corners, middle) &&
                   std::hypot(r.width, r.height) < 2.5 * extent(known.corners);
        });
    }

    // 还没去掉的（不小于 0 的）格子的中位数：底纹有多厉害。
    static double medianLeft(const cv::Mat& dev) {
        std::vector<float> left;
        std::copy_if(dev.begin<float>(), dev.end<float>(), std::back_inserter(left),
                     [](float v) { return v >= 0.0f; });
        if (left.empty()) return 0.0;
        const auto middle = left.begin() + static_cast<std::ptrdiff_t>(left.size() / 2);
        std::nth_element(left.begin(), middle, left.end());
        return *middle;
    }

    // 灰度变化多的地方，二维码只会在这里面。只处理这些地方，比处理整张图快，也更容易找到。
    // 变化有最厉害处的三分之一就算，标准差超过 max_deviation 的总算。白标签、工件的边、印的字变化比
    // 点阵码厉害得多，所以找到一批就去掉，在剩下的里面再找：剩下的要明显比这张图的底纹厉害才算。
    std::vector<cv::Rect> findBusy(double max_deviation) const {
        const cv::Rect whole(0, 0, gray_.cols, gray_.rows);
        const int cell = std::clamp(std::max(gray_.cols, gray_.rows) / 64, 4, 32);
        const cv::Size grid(gray_.cols / cell, gray_.rows / cell);
        if (grid.width < 8 || grid.height < 8) return {whole};
        cv::Mat f, mean, square, mean2, dev;
        gray_(cv::Rect(0, 0, grid.width * cell, grid.height * cell)).convertTo(f, CV_32F);
        cv::resize(f, mean, grid, 0, 0, cv::INTER_AREA);
        cv::multiply(f, f, square);
        cv::resize(square, mean2, grid, 0, 0, cv::INTER_AREA);
        cv::blur(mean2 - mean.mul(mean), dev, {3, 3});
        std::vector<cv::Rect> found;
        for (int round = 0; round < kBusyRounds; ++round) {
            double top = 0.0;
            cv::minMaxLoc(dev, nullptr, &top);
            double floor = 4.0;
            if (round > 0) {
                const double texture = medianLeft(dev);
                if (top < kOverTexture * texture) break;
                floor = std::max(floor, 0.5 * kOverTexture * texture);
            }
            const double limit =
                std::min(std::max(0.12 * top, floor), max_deviation * max_deviation);
            cv::Mat mask, labels, stats, centroids;
            cv::dilate(dev > limit, mask, cv::Mat::ones(3, 3, CV_8U));
            const int n = cv::connectedComponentsWithStats(mask, labels, stats, centroids);
            std::vector<cv::Rect> some;
            for (int i = 1; i < n; ++i) {
                const cv::Rect box(
                    stats.at<int>(i, cv::CC_STAT_LEFT), stats.at<int>(i, cv::CC_STAT_TOP),
                    stats.at<int>(i, cv::CC_STAT_WIDTH), stats.at<int>(i, cv::CC_STAT_HEIGHT));
                if (box.width < 3 || box.height < 3) continue;
                const cv::Rect grown((box.x - 1) * cell, (box.y - 1) * cell, (box.width + 2) * cell,
                                     (box.height + 2) * cell);
                some.push_back(grown & whole);
            }
            std::sort(some.begin(), some.end(),
                      [](const cv::Rect& a, const cv::Rect& b) { return a.area() > b.area(); });
            if (some.size() > 12) some.resize(12);
            found.insert(found.end(), some.begin(), some.end());
            dev.setTo(-1.0, mask);
        }
        return found;
    }

    const cv::Mat& gray_;
    const Options& options_;
    const Clock::time_point start_;
    std::vector<Result> results_;
    std::vector<Stripes> stripes_;
    bool stripes_ready_ = false;
    std::vector<std::vector<Result>> seen_;  // 每段条纹读出过、还没得到第二次证实的
    std::vector<cv::Rect> regions_;
};

}  // namespace

std::vector<Result> readCodes(const cv::Mat& gray, const Options& options) {
    if (gray.empty() || gray.type() != CV_8UC1) return {};
    return Reader(gray, options).run();
}

}  // namespace code
}  // namespace oi
