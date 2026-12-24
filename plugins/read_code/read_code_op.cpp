// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读一维码和二维码（任务 036）：
//   - read.code：在图上的一个区域里找码，读出内容。
//   - read.code_fixtured：区域跟着定位的位姿走。
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <opencv2/imgproc.hpp>
#include <string>
#include <utility>
#include <vector>

#include "code_reader.h"
#include "oi/cv_bridge.h"
#include "oi/op_params.h"
#include "oi/plugin_api.h"
#include "oi/text_region.h"

namespace {

using oi::code::Effort;
using oi::code::TextStyle;

struct SymbologyParam {
    const char* key;
    unsigned bits;
    bool on;  // 默认读不读；默认不读的收在高级参数里
    const char* label;
    const char* description;
};
constexpr SymbologyParam kSymbologies[] = {
    {"qr_code", oi::code::kQrCode, true, "QR 码", "Read QR Code, Micro QR Code and rMQR Code"},
    {"data_matrix", oi::code::kDataMatrix, true, "Data Matrix", "Read Data Matrix (ECC 200)"},
    {"code_128", oi::code::kCode128, true, "Code 128", "Read Code 128 and GS1-128"},
    {"code_39", oi::code::kCode39, true, "Code 39", "Read Code 39"},
    {"ean_upc", oi::code::kEanUpc, true, "EAN/UPC（商品条码）", "Read EAN-13, EAN-8, UPC-A, UPC-E"},
    {"code_93", oi::code::kCode93, false, "Code 93", "Read Code 93"},
    {"itf", oi::code::kItf, false, "ITF（交叉 25 码）",
     "Read Interleaved 2 of 5 with at least 6 digits; it has no error check of its own, so turn it "
     "on only when the part carries one"},
    {"codabar", oi::code::kCodabar, false, "Codabar（库德巴码）",
     "Read Codabar; it has no error check of its own"},
    {"pdf417", oi::code::kPdf417, false, "PDF417", "Read PDF417 and MicroPDF417"},
    {"aztec", oi::code::kAztec, false, "Aztec", "Read Aztec"},
    {"databar", oi::code::kDataBar, false, "GS1 DataBar", "Read GS1 DataBar"},
};

constexpr std::int64_t kMaxCodes = 100;
constexpr std::int64_t kMaxTimeoutMs = 60000;

class ReadCodeOp : public oi::IOperator {
public:
    explicit ReadCodeOp(bool fixtured) : fixtured_(fixtured) {}

    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = fixtured_ ? "read.code_fixtured" : "read.code";
        i.label = fixtured_ ? "读码（跟随定位）" : "读码";
        i.version = "0.1.0";
        // ZXing-C++ 是 Apache-2.0，里面的 libzueci 是 BSD-3-Clause；OpenCV 在 macOS 和 Linux 上
        // 静态链接并携带 zlib。
        i.license = "Apache-2.0 AND BSD-3-Clause AND Zlib";
        i.summary =
            "Find and read barcodes and 2D codes in any orientation, including dot-peened Data "
            "Matrix. Each detection is one code: text is the content, class_name the symbology, "
            "confidence the unused error correction of a 2D code (1 for barcodes), box a "
            "kRotatedRect whose angle_deg is the reading direction, contours the four corners "
            "clockwise from the top left of the code. Output text joins the contents from top to "
            "bottom, left to right with newlines. No code found is not an error. ";
        i.summary += fixtured_ ? "The region follows poses[pose_index]; nothing is read when that "
                                 "pose is missing"
                               : "The region is given in image coordinates";
        i.inputs = {{"image", "Image", "图像"}};
        if (fixtured_) i.inputs.push_back({"poses", "std::vector<Pose2D>", "定位位姿"});
        i.outputs = {{"detections", "std::vector<Detection>", "读到的码"},
                     {"count", "std::int64_t", "个数"},
                     {"text", "std::string", "全部内容"}};

        const std::vector<oi::ParamChoice> efforts = {
            {"fast", "快（清楚的码）"}, {"standard", "标准"}, {"thorough", "尽力（读不出时更慢）"}};
        const std::vector<oi::ParamChoice> styles = {{"readable", "照条码下面印的写"},
                                                     {"raw", "原样"},
                                                     {"escaped", "原样，控制字符写成 <GS> 这样"},
                                                     {"hex", "十六进制"}};
        i.params.push_back({"max_codes", "Stop once this many codes have been read",
                            std::int64_t{1}, 1.0, static_cast<double>(kMaxCodes), "图上有几个码"});
        for (const SymbologyParam& s : kSymbologies) {
            oi::ParamDef def{s.key, s.description, s.on, 0.0, 0.0, s.label};
            def.advanced = !s.on;
            i.params.push_back(std::move(def));
        }
        i.params.push_back({"effort",
                            "How many ways of enhancing the image to try before giving up; "
                            "dot-peened codes need standard or thorough",
                            std::string("standard"), 0.0, 0.0, "读码力度", "", efforts});
        i.params.push_back({"timeout_ms",
                            "Do not start another attempt after this time; the running one "
                            "finishes, so the total can be a bit longer. 0 means no limit",
                            std::int64_t{1000}, 0.0, static_cast<double>(kMaxTimeoutMs),
                            "最长时间（0 为不限）", "ms"});
        oi::addTextRegionParams(fixtured_, &i.params);
        i.params.push_back(oi::advancedParam(
            {"check_digit", "Drop Code 39 and ITF codes whose optional check digit is wrong", false,
             0.0, 0.0, "检查 Code 39、ITF 的校验位"}));
        i.params.push_back(oi::advancedParam(
            {"text_style",
             "readable: as printed under the code, GS1 fields in parentheses; raw: the exact "
             "content; escaped: raw with control characters spelled out; hex: bytes",
             std::string("readable"), 0.0, 0.0, "内容怎么写", "", styles}));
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
            return {oi::StatusCode::kInternal, "unknown exception in read.code::init"};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& input_keys,
                   const std::vector<std::string>& output_keys) override {
        try {
            if (!initialized_) {
                return {oi::StatusCode::kFailedPrecondition, "read.code is not initialized"};
            }
            if (input_keys.size() != (fixtured_ ? 2u : 1u) || output_keys.size() != 3) {
                return {oi::StatusCode::kInvalidArgument,
                        fixtured_ ? "read.code_fixtured expects 2 inputs and 3 outputs"
                                  : "read.code expects 1 input and 3 outputs"};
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
            std::vector<oi::Detection> detections;
            if (placed) readRegion(oi::toMat(*image), region, &detections);
            ctx.set(output_keys[1], static_cast<std::int64_t>(detections.size()));
            ctx.set(output_keys[2], oi::joinTexts(detections));
            ctx.set(output_keys[0], std::move(detections));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown exception in read.code::run"};
        }
    }

private:
    oi::Status load(const oi::Params& params) {
        oi::code::Options options;
        options.symbologies = 0;
        for (const SymbologyParam& s : kSymbologies) {
            bool on = false;
            const oi::Status st = oi::readParam(params, s.key, s.on, &on);
            if (!st.ok()) return st;
            if (on) options.symbologies |= s.bits;
        }
        if (options.symbologies == 0) {
            return {oi::StatusCode::kInvalidArgument, "at least one kind of code must be enabled"};
        }
        std::int64_t max_codes = 0, timeout_ms = 0;
        std::string effort, style;
        oi::Status st =
            oi::readParam(params, "max_codes", std::int64_t{1}, 1, kMaxCodes, &max_codes);
        if (st.ok()) {
            st = oi::readParam(params, "timeout_ms", std::int64_t{1000}, 0, kMaxTimeoutMs,
                               &timeout_ms);
        }
        if (st.ok()) st = oi::readParam(params, "effort", "standard", &effort);
        if (st.ok()) st = oi::readParam(params, "check_digit", false, &options.check_digit);
        if (st.ok()) st = oi::readParam(params, "text_style", "readable", &style);
        if (st.ok()) st = oi::readTextRegion(params, &region_);
        if (st.ok() && fixtured_) {
            st = oi::readParam(params, "pose_index", std::int64_t{0}, 0, 1000, &pose_index_);
        }
        if (!st.ok()) return st;
        options.max_codes = static_cast<int>(max_codes);
        options.timeout_ms = static_cast<int>(timeout_ms);

        if (effort == "fast") {
            options.effort = Effort::kFast;
        } else if (effort == "standard") {
            options.effort = Effort::kStandard;
        } else if (effort == "thorough") {
            options.effort = Effort::kThorough;
        } else {
            return oi::paramError("effort", "must be fast, standard or thorough");
        }
        if (style == "readable") {
            options.text_style = TextStyle::kReadable;
        } else if (style == "raw") {
            options.text_style = TextStyle::kRaw;
        } else if (style == "escaped") {
            options.text_style = TextStyle::kEscaped;
        } else if (style == "hex") {
            options.text_style = TextStyle::kHex;
        } else {
            return oi::paramError("text_style", "must be readable, raw, escaped or hex");
        }
        options_ = options;
        return oi::Status::Ok();
    }

    // 转成 8 位灰度。返回的图可能就是 src，不能往里写。
    // 16 位和浮点图不知道用了多大的范围（12 位相机只到 4095），按这一块的最暗、最亮拉开。
    cv::Mat toGray8(const cv::Mat& src) {
        cv::Mat gray = src;
        if (src.channels() != 1) {
            cv::cvtColor(src, gray_,
                         src.channels() == 3 ? cv::COLOR_BGR2GRAY : cv::COLOR_BGRA2GRAY);
            gray = gray_;
        }
        if (gray.depth() == CV_8U) return gray;
        double low = 0.0, high = 0.0;
        cv::minMaxLoc(gray, &low, &high);
        const double gain = high > low ? 255.0 / (high - low) : 0.0;
        gray.convertTo(bytes_, CV_8U, gain, -low * gain);
        return bytes_;
    }

    void readRegion(const cv::Mat& image, const oi::TextRegion& region,
                    std::vector<oi::Detection>* detections) {
        oi::TextFrame frame;
        cv::Rect used;
        if (!oi::placeTextRegion(region, image.size(), 2, &frame, &used)) return;
        cv::Mat patch;
        if (region.wholeImage()) {
            patch = toGray8(image);
        } else {
            // 转正了再读：区域外面的码不会混进来，沿着区域放的一维码也正好是横的。
            oi::TextFrame local = frame;
            local.origin -= cv::Point2d(used.x, used.y);
            local.crop(toGray8(image(used)), cv::INTER_CUBIC, &patch_);
            patch = patch_;
        }
        for (oi::code::Result& r : oi::code::readCodes(patch, options_)) {
            oi::Detection det;
            det.class_id = r.class_id;
            det.class_name = std::move(r.symbology);
            det.text = std::move(r.text);
            det.confidence = r.quality;
            cv::Point2d c[4];
            for (int i = 0; i < 4; ++i) c[i] = frame.toImage(r.corners[i]);
            cv::Point2d right = c[1] - c[0] + c[2] - c[3];
            const double length = cv::norm(right);
            right = length > 0.0 ? right * (1.0 / length) : frame.right;
            const double height = 0.5 * (cv::norm(c[3] - c[0]) + cv::norm(c[2] - c[1]));
            oi::setTextBox((c[0] + c[1] + c[2] + c[3]) * 0.25, right, 0.5 * length,
                           std::max(1.0, height), &det);
            // 有透视时四个角不是矩形，照实写。
            for (std::size_t i = 0; i < 4; ++i) det.contours[0][i] = {c[i].x, c[i].y};
            detections->push_back(std::move(det));
        }
        oi::sortInReadingOrder(region.wholeImage() ? 0.0 : region.angle_deg, detections);
    }

    const bool fixtured_;
    bool initialized_ = false;
    oi::code::Options options_;
    oi::TextRegion region_;
    std::int64_t pose_index_ = 0;

    // 热路径复用的缓冲。
    cv::Mat gray_;
    cv::Mat bytes_;
    cv::Mat patch_;
};

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    *out_status = registry->add(
        []() -> std::unique_ptr<oi::IOperator> { return std::make_unique<ReadCodeOp>(false); });
    if (!out_status->ok()) return;
    *out_status = registry->add(
        []() -> std::unique_ptr<oi::IOperator> { return std::make_unique<ReadCodeOp>(true); });
}
