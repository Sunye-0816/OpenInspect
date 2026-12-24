// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 传统算法的文字识别（任务 037）：
//   - read.ocr_font：在图上的一个区域里把字一个个分出来，和教过的字模比，读出内容。
//   - read.ocr_font_fixtured：区域跟着定位的位姿走。
// 不用深度学习模型。适合喷码机、激光打标机这类字体固定的字；字模在界面里用现场的图教。
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <opencv2/imgproc.hpp>
#include <string>
#include <utility>
#include <vector>

#include "line_finder.h"
#include "line_reader.h"
#include "ocr_font.h"
#include "oi/charset.h"
#include "oi/cv_bridge.h"
#include "oi/op_params.h"
#include "oi/plugin_api.h"
#include "oi/text_region.h"

namespace oi_read_ocr_font {
namespace {

// 点阵字先模糊到点连成笔画，σ 取点距的这么多倍。比 read.ocr 的 0.3 大一点：两点中间要明显比点的
// 一半亮（或暗），分出来的笔画才不断。
constexpr double kDotSmoothing = 0.36;
constexpr std::size_t kMaxLines = 200;
constexpr char kUnreadable[] = "?";

// 转成 8 位灰度。返回的图在 src、*bytes 或 *gray 里，不能往里写。
cv::Mat toGray8(const cv::Mat& src, cv::Mat* bytes, cv::Mat* gray) {
    cv::Mat view = src;
    if (src.depth() == CV_16U) {
        src.convertTo(*bytes, CV_8U, 1.0 / 257.0, -0.498);  // 整除 257，和 read.ocr 一样
        view = *bytes;
    } else if (src.depth() == CV_32F) {
        src.convertTo(*bytes, CV_8U, 255.0);
        view = *bytes;
    }
    if (view.channels() == 1) return view;
    cv::cvtColor(view, *gray, view.channels() == 3 ? cv::COLOR_BGR2GRAY : cv::COLOR_BGRA2GRAY);
    return *gray;
}

// 从一个区域里读到的东西，坐标是原图的。
struct Reading {
    std::vector<oi::Detection> lines;
    std::vector<oi::Detection> chars;
    std::string glyphs;  // 逗号隔开的 JSON
    double score_sum = 0.0;

    // 平均每个字的得分，没有字时是 0。
    double quality() const {
        return chars.empty() ? 0.0 : score_sum / static_cast<double>(chars.size());
    }
};

class ReadOcrFontOp : public oi::IOperator {
public:
    explicit ReadOcrFontOp(bool fixtured) : fixtured_(fixtured) {}

    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = fixtured_ ? "read.ocr_font_fixtured" : "read.ocr_font";
        i.label = fixtured_ ? "读文字（教字模，跟随定位）" : "读文字（教字模）";
        i.version = "0.1.0";
        // OpenCV 在 macOS 和 Linux 上静态链接并携带 zlib；字模文件用 nlohmann/json 读写
        // （MIT，其中的 Hedley 是 CC0-1.0）。
        i.license = "Apache-2.0 AND Zlib AND MIT AND CC0-1.0";
        i.summary =
            "Read fixed-font print by splitting it into characters and comparing each one with "
            "taught samples; no deep learning model. Each detection is one line: text is the "
            "content with ? for characters below min_score, confidence the score of its least "
            "certain character, box a kRotatedRect whose angle_deg is the reading direction. "
            "Output text joins the lines from top to bottom with newlines. The text may be tilted "
            "by up to 6 degrees within the region. ";
        i.summary += fixtured_ ? "The region follows poses[pose_index]; nothing is read when that "
                                 "pose is missing"
                               : "The region is given in image coordinates";
        i.inputs = {{"image", "Image", "图像"}};
        if (fixtured_) i.inputs.push_back({"poses", "std::vector<Pose2D>", "定位位姿"});
        i.outputs = {{"detections", "std::vector<Detection>", "读到的文字行"},
                     {"count", "std::int64_t", "行数"},
                     {"text", "std::string", "全部内容"},
                     {"chars", "std::vector<Detection>", "一个个字"},
                     {"glyphs", "std::string", "教字用的字模"}};

        const std::vector<oi::ParamChoice> polarities = {
            {"auto", "自动"}, {"dark", "字比背景暗"}, {"light", "字比背景亮"}};
        i.params.push_back({"font_path",
                            "Font file with the taught characters; empty reads every character as "
                            "?, which is how teaching starts",
                            std::string(), 0.0, 0.0, "字模文件"});
        oi::addTextRegionParams(fixtured_, &i.params);
        i.params.push_back({"polarity", "Whether the characters are darker than the background",
                            std::string("auto"), 0.0, 0.0, "字的明暗", "", polarities});
        i.params.push_back({"charset",
                            "Characters that can occur, with ranges, e.g. 0-9A-Z/- (a dash at "
                            "either end is a dash); empty allows everything in the font",
                            std::string(), 0.0, 0.0, "只认这些字"});
        i.params.push_back({"dot_pitch",
                            "Distance between neighbouring dots of dot matrix print; the dots are "
                            "blurred into strokes before reading. 0 for ordinary print",
                            0.0, 0.0, 100.0, "点阵字的点距（0 为普通字）", "px"});
        i.params.push_back(
            {"min_score", "Characters scoring below this read as ?", 0.5, 0.0, 1.0, "最低得分"});
        i.params.push_back(
            {"min_height", "Ignore text lower than this", 8.0, 3.0, 10000.0, "字最矮", "px"});
        i.params.push_back({"max_height", "Ignore text taller than this; 0 for no limit", 0.0, 0.0,
                            10000.0, "字最高（0 为不限）", "px"});
        i.params.push_back(oi::advancedParam(
            {"teach",
             "Write the characters found to the glyphs output, in the format of the glyphs of a "
             "font file",
             false, 0.0, 0.0, "输出字模"}));
        i.params.push_back(oi::advancedParam(
            {"teach_text",
             "What the image says, one line per text line. Lines are split into this many "
             "characters and labelled with them. Only used when teach is on",
             std::string(), 0.0, 0.0, "图上的内容"}));
        return i;
    }

    oi::Status init(const oi::Params& params) override {
        try {
            initialized_ = false;
            const oi::Status st = load(params);
            initialized_ = st.ok();
            return st;
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown exception in read.ocr_font::init"};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& input_keys,
                   const std::vector<std::string>& output_keys) override {
        try {
            if (!initialized_) {
                return {oi::StatusCode::kFailedPrecondition, "read.ocr_font is not initialized"};
            }
            if (input_keys.size() != (fixtured_ ? 2u : 1u) || output_keys.size() != 5) {
                return {oi::StatusCode::kInvalidArgument,
                        fixtured_ ? "read.ocr_font_fixtured expects 2 inputs and 5 outputs"
                                  : "read.ocr_font expects 1 input and 5 outputs"};
            }
            const auto* image = ctx.get<oi::Image>(input_keys[0]);
            if (image == nullptr || image->empty()) {
                return {oi::StatusCode::kInvalidArgument, "input image is missing or empty"};
            }
            if (image->channels != 1 && image->channels != 3 && image->channels != 4) {
                return {oi::StatusCode::kInvalidArgument,
                        "unsupported image channel count: " + std::to_string(image->channels)};
            }

            oi::TextRegion region = region_;
            bool placed = true;
            if (fixtured_) {
                const auto* poses = ctx.get<std::vector<oi::Pose2D>>(input_keys[1]);
                if (poses == nullptr) {
                    return {oi::StatusCode::kNotFound, "no poses at " + input_keys[1]};
                }
                placed = oi::followPose(region_, *poses, pose_index_, &region);
            }
            Reading reading;
            if (placed) readRegion(*image, region, &reading);
            ctx.set(output_keys[1], static_cast<std::int64_t>(reading.lines.size()));
            ctx.set(output_keys[2], oi::joinTexts(reading.lines));
            ctx.set(output_keys[0], std::move(reading.lines));
            ctx.set(output_keys[3], std::move(reading.chars));
            ctx.set(output_keys[4], teach_ ? "[" + reading.glyphs + "]" : std::string());
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown exception in read.ocr_font::run"};
        }
    }

private:
    oi::Status load(const oi::Params& params) {
        std::string font_path, polarity, charset, teach_text;
        oi::Status st = oi::readParam(params, "font_path", "", &font_path);
        if (st.ok()) st = oi::readTextRegion(params, &region_);
        if (st.ok()) st = oi::readParam(params, "polarity", "auto", &polarity);
        if (st.ok()) st = oi::readParam(params, "charset", "", &charset);
        if (st.ok()) st = oi::readParam(params, "dot_pitch", 0.0, 0.0, 100.0, &dot_pitch_);
        if (st.ok()) st = oi::readParam(params, "min_score", 0.5, 0.0, 1.0, &min_score_);
        if (st.ok()) {
            st = oi::readParam(params, "min_height", 8.0, 3.0, 10000.0, &finder_.min_height);
        }
        if (st.ok()) {
            st = oi::readParam(params, "max_height", 0.0, 0.0, 10000.0, &finder_.max_height);
        }
        if (st.ok()) st = oi::readParam(params, "teach", false, &teach_);
        if (st.ok()) st = oi::readParam(params, "teach_text", "", &teach_text);
        if (st.ok() && fixtured_) {
            st = oi::readParam(params, "pose_index", std::int64_t{0}, 0, 1000, &pose_index_);
        }
        if (!st.ok()) return st;
        if (polarity != "auto" && polarity != "dark" && polarity != "light") {
            return oi::paramError("polarity", "must be auto, dark or light");
        }
        polarity_ = std::move(polarity);
        if (finder_.max_height > 0.0 && finder_.max_height < finder_.min_height) {
            return oi::paramError("max_height", "is smaller than 'min_height'");
        }
        std::vector<oi::CharRange> allowed;
        st = oi::parseCharset(charset, &allowed);
        if (!st.ok()) return st;

        expected_.clear();
        if (teach_ && !teach_text.empty()) {
            std::vector<std::string> chars;
            if (!oi::splitUtf8(teach_text, &chars)) {
                return oi::paramError("teach_text", "is not valid UTF-8");
            }
            expected_.emplace_back();
            for (std::string& c : chars) {
                if (c == "\n") {
                    expected_.emplace_back();
                } else if (c != " " && c != "\r" && c != "\t") {
                    expected_.back().push_back(std::move(c));
                }
            }
            // 空行（多半是末尾多按的回车）不对应图上的行。
            expected_.erase(
                std::remove_if(expected_.begin(), expected_.end(),
                               [](const std::vector<std::string>& line) { return line.empty(); }),
                expected_.end());
        }

        font_.samples.clear();
        if (!font_path.empty()) {
            st = loadFont(font_path, &font_);
            if (!st.ok()) return st;
            auto& samples = font_.samples;
            const bool had_samples = !samples.empty();
            samples.erase(std::remove_if(
                              samples.begin(), samples.end(),
                              [&](const FontSample& s) { return !oi::inCharset(allowed, s.text); }),
                          samples.end());
            if (had_samples && samples.empty()) {
                return oi::paramError("charset", "leaves no character of the font");
            }
        }
        reader_.setFont(&font_);
        return oi::Status::Ok();
    }

    void readRegion(const oi::Image& image, const oi::TextRegion& region, Reading* out) {
        const cv::Mat full = oi::toMat(image);
        oi::TextFrame frame;
        cv::Rect used;
        // 区域外面多取一圈，字贴着区域的边时背景才估得准。外面的字不要。
        const int margin = region.wholeImage()
                               ? 0
                               : static_cast<int>(std::clamp(
                                     0.5 * std::min(region.width, region.height), 8.0, 100.0));
        if (!oi::placeTextRegion(region, full.size(), margin + 2, &frame, &used)) return;
        finder_.inside =
            cv::Rect2d(margin - 0.5, margin - 0.5, frame.size.width, frame.size.height);
        frame.origin = frame.toImage(cv::Point2d(-margin, -margin));
        frame.size += cv::Size(2 * margin, 2 * margin);
        gray_ = toGray8(full(used), &bytes_buf_, &gray_buf_);
        if (dot_pitch_ > 0.0) {
            // 点很小时，模糊以后和背景只差几个灰度，所以用 16 位算，再把明暗拉开。
            const double sigma = kDotSmoothing * dot_pitch_;
            gray_.convertTo(smooth_buf_, CV_16U, 256.0);
            cv::GaussianBlur(smooth_buf_, smooth_buf_, cv::Size(), sigma, sigma,
                             cv::BORDER_REPLICATE);
            double low = 0.0;
            double high = 0.0;
            cv::minMaxLoc(smooth_buf_, &low, &high);
            const double gain = 255.0 / std::max(high - low, 256.0 * 32.0);
            smooth_buf_.convertTo(gray_buf_, CV_8U, gain, -low * gain);
            gray_ = gray_buf_;
        }
        cv::Mat patch = gray_;
        if (!region.wholeImage()) {
            oi::TextFrame local = frame;
            local.origin -= cv::Point2d(used.x, used.y);
            local.crop(gray_, cv::INTER_LINEAR, &patch_);
            patch = patch_;
        }

        const bool dark = polarity_ == "auto" ? inkIsDark(patch) : polarity_ == "dark";
        readPatch(patch, frame, dark, out);
        if (polarity_ == "auto" && !font_.samples.empty() && out->quality() < 0.8) {
            // 明暗可能猜反了，反过来再读一次，留读得好的。
            Reading other;
            readPatch(patch, frame, !dark, &other);
            if (other.quality() > out->quality()) *out = std::move(other);
        }
    }

    // frame 是 patch 在原图的位置。
    void readPatch(const cv::Mat& patch, const oi::TextFrame& frame, bool dark, Reading* out) {
        std::vector<LinePlace> places = findLines(patch, dark, finder_);
        if (places.size() > kMaxLines) places.resize(kMaxLines);
        if (!expected_.empty()) keepWidest(expected_.size(), &places);
        static const std::vector<std::string> kNothing;
        std::vector<ReadChar> chars;
        for (std::size_t i = 0; i < places.size(); ++i) {
            if (!takeLine(patch, dark, finder_, places[i], &line_)) continue;
            reader_.read(line_, expected_.size() == places.size() ? expected_[i] : kNothing,
                         &chars);
            dropDust(line_.height(), &chars);
            if (!chars.empty()) report(chars, frame, out);
        }
    }

    // 教字时脏点也会凑成行。只留最宽的 count 行，次序不变。
    static void keepWidest(std::size_t count, std::vector<LinePlace>* places) {
        while (places->size() > count) {
            places->erase(std::min_element(
                places->begin(), places->end(),
                [](const LinePlace& a, const LinePlace& b) { return a.width < b.width; }));
        }
    }

    // 又小又不像任何字的是脏点；离得远的小东西，在一行的头尾时也是。一行里几乎没有认识的字，说明它不是字。
    void dropDust(double height, std::vector<ReadChar>* chars) const {
        const auto unknown = [&](const ReadChar& c) { return c.score < min_score_; };
        if (font_.samples.empty()) return;
        chars->erase(std::remove_if(chars->begin(), chars->end(),
                                    [&](const ReadChar& c) {
                                        return unknown(c) && c.box.height < 0.4 * height &&
                                               c.box.width < 0.4 * height;
                                    }),
                     chars->end());
        const auto stray = [&](const ReadChar& c, const ReadChar& left, const ReadChar& right) {
            const int gap = right.box.x - left.box.x - left.box.width;
            return c.box.height < 0.5 * height && gap > 0.8 * height;
        };
        while (chars->size() > 1 && stray((*chars)[0], (*chars)[0], (*chars)[1])) {
            chars->erase(chars->begin());
        }
        while (chars->size() > 1 &&
               stray(chars->back(), (*chars)[chars->size() - 2], chars->back())) {
            chars->pop_back();
        }
        const auto bad = std::count_if(chars->begin(), chars->end(), unknown);
        if (!teach_ && bad * 4 > static_cast<std::ptrdiff_t>(chars->size()) * 3) chars->clear();
    }

    void report(const std::vector<ReadChar>& chars, const oi::TextFrame& frame,
                Reading* out) const {
        const cv::Point2d right = frame.right * line_.right.x + frame.down() * line_.right.y;
        const auto place = [&](const cv::Rect& box, oi::Detection* det) {
            const cv::Point2d center(box.x + (box.width - 1) / 2.0, box.y + (box.height - 1) / 2.0);
            oi::setTextBox(frame.toImage(line_.toSource(center)), right, box.width / line_.scale,
                           box.height / line_.scale, det);
        };
        oi::Detection line;
        line.class_id = 0;
        line.class_name = "text";
        line.confidence = 1.0f;
        cv::Rect all;
        for (const ReadChar& c : chars) {
            oi::Detection one;
            one.class_id = 0;
            one.class_name = "char";
            one.text = c.score < min_score_ || c.text.empty() ? kUnreadable : c.text;
            one.confidence = static_cast<float>(c.score);
            place(c.box, &one);
            if (c.space_before && !line.text.empty()) line.text += ' ';
            line.text += one.text;
            line.confidence = std::min(line.confidence, one.confidence);
            all |= c.box;
            out->score_sum += c.score;
            if (teach_) {
                if (!out->glyphs.empty()) out->glyphs += ',';
                out->glyphs += glyphToJson(one.text, c.glyph);
            }
            out->chars.push_back(std::move(one));
        }
        place(all, &line);
        out->lines.push_back(std::move(line));
    }

    const bool fixtured_;
    bool initialized_ = false;
    oi::TextRegion region_;
    std::int64_t pose_index_ = 0;
    std::string polarity_ = "auto";
    double dot_pitch_ = 0.0;
    double min_score_ = 0.5;
    FinderOptions finder_;
    bool teach_ = false;
    std::vector<std::vector<std::string>> expected_;  // 每行一个字一个字的
    OcrFont font_;
    LineReader reader_;

    // 热路径复用的缓冲。
    cv::Mat bytes_buf_;
    cv::Mat gray_buf_;
    cv::Mat smooth_buf_;
    cv::Mat gray_;  // 只读，可能指着输入图
    cv::Mat patch_;
    LineImage line_;
};

}  // namespace
}  // namespace oi_read_ocr_font

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    using oi_read_ocr_font::ReadOcrFontOp;
    *out_status = registry->add(
        []() -> std::unique_ptr<oi::IOperator> { return std::make_unique<ReadOcrFontOp>(false); });
    if (!out_status->ok()) return;
    *out_status = registry->add(
        []() -> std::unique_ptr<oi::IOperator> { return std::make_unique<ReadOcrFontOp>(true); });
}
