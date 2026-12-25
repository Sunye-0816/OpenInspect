// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 深度学习文字识别（任务 037）：
//   - read.ocr：在图上的一个区域里找文字行，读出内容。
//   - read.ocr_fixtured：区域跟着定位的位姿走。
// 模型是随程序带的 PP-OCRv6（cmake/OiOcrModels.cmake），推理后端从宿主注册表取。
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <opencv2/imgproc.hpp>
#include <string>
#include <utility>
#include <vector>

#include "oi/cv_bridge.h"
#include "oi/op_params.h"
#include "oi/plugin_api.h"
#include "oi/text_region.h"
#include "text_detector.h"
#include "text_recognizer.h"

namespace oi_read_ocr {
namespace {

// 最没把握的字低于它时，转 180° 再读一次。
constexpr double kSureScore = 0.8;
// 区域外面留一圈，找到的行可以稍微超出区域。
constexpr int kMargin = 64;
// 找字以前给区域四周补一圈（重复边上的像素）。字挨着图边时模型会漏掉头尾的字；补的不是真的图，
// 不会读到区域外面的字。
constexpr int kRegionPadding = 32;
// 点阵字的点和点之间是空的，模型常常找不到或者读错。先模糊到点连成笔画，σ 取点距的这么多倍
// （合成的 5×7 点阵试过 0.25、0.35 一样好，0.45 就糊了）。
constexpr double kDotSmoothing = 0.3;

// 改了要重新加载模型或增减模型的参数：须先停止运行再改。
oi::ParamDef needsStopParam(oi::ParamDef def) {
    def.needs_stop = true;
    return def;
}

struct Line {
    TextLine place;  // 原图坐标
    ReadResult read;
};

// 转成 8 位 BGR，模型就是用这样的图训练的。返回的图在 src、*bytes 或 *color 里，不能往里写。
cv::Mat toBgr8(const cv::Mat& src, cv::Mat* bytes, cv::Mat* color) {
    cv::Mat view = src;
    if (src.depth() == CV_16U) {
        // 整除 257，和别的深度学习算子一样。
        src.convertTo(*bytes, CV_8U, 1.0 / 257.0, -0.498);
        view = *bytes;
    } else if (src.depth() == CV_32F) {
        src.convertTo(*bytes, CV_8U, 255.0);
        view = *bytes;
    }
    if (view.channels() == 3) return view;
    cv::cvtColor(view, *color, view.channels() == 1 ? cv::COLOR_GRAY2BGR : cv::COLOR_BGRA2BGR);
    return *color;
}

class ReadOcrOp : public oi::IOperator {
public:
    explicit ReadOcrOp(bool fixtured) : fixtured_(fixtured) {}

    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = fixtured_ ? "read.ocr_fixtured" : "read.ocr";
        i.label = fixtured_ ? "读文字（深度学习，跟随定位）" : "读文字（深度学习）";
        i.version = "0.1.0";
        // OpenCV 在 macOS 和 Linux 上静态链接并携带 zlib；PP-OCRv6 是 Apache-2.0。
        i.license = "Apache-2.0 AND Zlib";
        i.summary =
            "Find text lines and read them with PP-OCRv6 through the host inference backend. "
            "Each detection is one line: text is the content, confidence the score of its least "
            "certain character, box a kRotatedRect whose angle_deg is the reading direction, "
            "contours the four corners clockwise from the top left of the text. Output text joins "
            "the lines from top to bottom, left to right with newlines. At most 200 lines are "
            "read. ";
        i.summary += fixtured_ ? "The region follows poses[pose_index]; nothing is read when that "
                                 "pose is missing"
                               : "The region is given in image coordinates";
        i.inputs = {{"image", "Image", "图像"}};
        if (fixtured_) i.inputs.push_back({"poses", "std::vector<Pose2D>", "定位位姿"});
        i.outputs = {{"detections", "std::vector<Detection>", "读到的文字行"},
                     {"count", "std::int64_t", "行数"},
                     {"text", "std::string", "全部内容"}};

        const std::vector<oi::ParamChoice> models = {{"small", "小（推荐）"},
                                                     {"tiny", "微型（最快）"},
                                                     {"medium", "中（更准，更慢）"},
                                                     {"custom", "自己的模型"}};
        const std::vector<oi::ParamChoice> layouts = {{"auto", "自动找文字行"},
                                                      {"line", "整个区域就是一行字"}};
        i.params.push_back(
            needsStopParam({"model", "PP-OCRv6 model size, or custom to use the two model paths",
                            std::string("small"), 0.0, 0.0, "模型", "", models}));
        oi::addTextRegionParams(fixtured_, &i.params);
        i.params.push_back(needsStopParam(
            {"layout",
             "auto finds the text lines in the region; line reads the whole region as one line, "
             "which is faster",
             std::string("auto"), 0.0, 0.0, "怎么找字", "", layouts}));
        i.params.push_back({"charset",
                            "Characters that can occur, with ranges, e.g. 0-9A-Z/- (a dash at "
                            "either end is a dash); empty allows everything the model knows",
                            std::string(), 0.0, 0.0, "只认这些字"});
        i.params.push_back({"dot_pitch",
                            "Distance between neighbouring dots of dot matrix print; the dots are "
                            "blurred into strokes before reading. 0 for ordinary print",
                            0.0, 0.0, 100.0, "点阵字的点距（0 为普通字）", "px"});
        i.params.push_back({"min_score",
                            "Drop lines whose least certain character scores below this", 0.3, 0.0,
                            1.0, "最低得分"});
        i.params.push_back({"read_flipped",
                            "Read uncertain lines again rotated by 180 degrees and keep the better "
                            "result",
                            true, 0.0, 0.0, "倒着的字也读"});
        i.params.push_back(needsStopParam(oi::advancedParam(
            {"max_side",
             "Long side of the image given to the detection model; larger finds smaller text but "
             "takes longer",
             std::int64_t{1280}, 320.0, 4000.0, "找字的图片长边", "px"})));
        i.params.push_back(
            oi::advancedParam({"box_threshold", "Drop detected boxes with a lower average score",
                               0.45, 0.0, 1.0, "找字的把握"}));
        i.params.push_back(needsStopParam(
            oi::advancedParam({"det_model_path", "Detection model.onnx used when model is custom",
                               std::string(), 0.0, 0.0, "找字的模型文件"})));
        i.params.push_back(needsStopParam(
            oi::advancedParam({"rec_model_path", "Recognition model.onnx used when model is custom",
                               std::string(), 0.0, 0.0, "读字的模型文件"})));
        i.params.push_back(needsStopParam(oi::advancedParam(
            {"backend", "Inference backend name passed to Registry::createBackend",
             std::string("auto"), 0.0, 0.0, "推理后端"})));
        i.params.push_back(
            needsStopParam(oi::advancedParam({"device", "Target device, e.g. auto, cpu, gpu, gpu:0",
                                              std::string("auto"), 0.0, 0.0, "设备"})));
        return i;
    }

    void setHost(const oi::HostServices& host) override {
        registry_ = host.registry;
        previous_ = host.previous;
    }

    oi::Status init(const oi::Params& params) override {
        try {
            // 宿主指针只保证在 init() 返回前有效，取出后立即清空。
            BackendChoice choice;
            choice.registry = registry_;
            const oi::IOperator* previous = previous_;
            registry_ = nullptr;
            previous_ = nullptr;
            initialized_ = false;
            loaded_models_.reset();
            detector_.reset();
            recognizer_.reset();
            const oi::Status st = load(params, &choice, previous);
            if (!st.ok()) {
                loaded_models_.reset();
                detector_.reset();
                recognizer_.reset();
            }
            initialized_ = st.ok();
            return st;
        } catch (const std::exception& e) {
            loaded_models_.reset();
            detector_.reset();
            recognizer_.reset();
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            loaded_models_.reset();
            detector_.reset();
            recognizer_.reset();
            return {oi::StatusCode::kInternal, "unknown exception in read.ocr::init"};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& input_keys,
                   const std::vector<std::string>& output_keys) override {
        try {
            if (!initialized_) {
                return {oi::StatusCode::kFailedPrecondition, "read.ocr is not initialized"};
            }
            if (input_keys.size() != (fixtured_ ? 2u : 1u) || output_keys.size() != 3) {
                return {oi::StatusCode::kInvalidArgument,
                        fixtured_ ? "read.ocr_fixtured expects 2 inputs and 3 outputs"
                                  : "read.ocr expects 1 input and 3 outputs"};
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
            if (placed) {
                const oi::Status st = readRegion(*image, region, &detections);
                if (!st.ok()) return st;
            }
            ctx.set(output_keys[1], static_cast<std::int64_t>(detections.size()));
            ctx.set(output_keys[2], oi::joinTexts(detections));
            ctx.set(output_keys[0], std::move(detections));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown exception in read.ocr::run"};
        }
    }

private:
    // 加载完成后只读，改非 needs_stop 参数的新实例共用它，不重新加载检测与识别模型。
    struct LoadedModels {
        std::string model;
        std::string layout;
        std::string det_model_path;
        std::string rec_model_path;
        std::string backend_name;
        std::string device;
        int max_side = 1280;
        std::shared_ptr<const LoadedTextDetector> detector;
        std::shared_ptr<const LoadedTextRecognizer> recognizer;

        bool matchesKey(const std::string& m, const std::string& l, const std::string& det_p,
                        const std::string& rec_p, const std::string& b, const std::string& d,
                        int side) const {
            return model == m && layout == l && det_model_path == det_p &&
                   rec_model_path == rec_p && backend_name == b && device == d && max_side == side;
        }
    };

    oi::Status load(const oi::Params& params, BackendChoice* choice,
                    const oi::IOperator* previous) {
        std::string model, layout, charset, det_path, rec_path;
        DetectorOptions detector;
        std::int64_t max_side = 0;
        oi::Status st = oi::readParam(params, "model", "small", &model);
        if (st.ok()) st = oi::readTextRegion(params, &region_);
        if (st.ok()) st = oi::readParam(params, "layout", "auto", &layout);
        if (st.ok()) st = oi::readParam(params, "charset", "", &charset);
        if (st.ok()) st = oi::readParam(params, "dot_pitch", 0.0, 0.0, 100.0, &dot_pitch_);
        if (st.ok()) st = oi::readParam(params, "min_score", 0.3, 0.0, 1.0, &min_score_);
        if (st.ok()) st = oi::readParam(params, "read_flipped", true, &read_flipped_);
        if (st.ok()) {
            st = oi::readParam(params, "max_side", std::int64_t{1280}, 320, 4000, &max_side);
        }
        if (st.ok()) {
            st = oi::readParam(params, "box_threshold", 0.45, 0.0, 1.0, &detector.box_threshold);
        }
        if (st.ok()) st = oi::readParam(params, "det_model_path", "", &det_path);
        if (st.ok()) st = oi::readParam(params, "rec_model_path", "", &rec_path);
        if (st.ok()) st = oi::readParam(params, "backend", "auto", &choice->backend);
        if (st.ok()) st = oi::readParam(params, "device", "auto", &choice->device);
        if (st.ok() && fixtured_) {
            st = oi::readParam(params, "pose_index", std::int64_t{0}, 0, 1000, &pose_index_);
        }
        if (!st.ok()) return st;
        detector.max_side = static_cast<int>(max_side);

        if (layout != "auto" && layout != "line") {
            return oi::paramError("layout", "must be auto or line");
        }
        find_lines_ = layout == "auto";
        if (model == "custom") {
            if (find_lines_ && det_path.empty()) {
                return oi::paramError("det_model_path", "is required when model is custom");
            }
            if (rec_path.empty()) {
                return oi::paramError("rec_model_path", "is required when model is custom");
            }
        } else if (model != "tiny" && model != "small" && model != "medium") {
            return oi::paramError("model", "must be tiny, small, medium or custom");
        }

        std::shared_ptr<const LoadedModels> loaded;
        if (const auto* prev = dynamic_cast<const ReadOcrOp*>(previous)) {
            if (prev->fixtured_ == fixtured_) {
                // 旧实例可能正在另一线程 run()，只读它 init() 后不再变的 loaded_models_ 共享指针。
                const std::shared_ptr<const LoadedModels> prev_models = prev->loaded_models_;
                if (prev_models &&
                    prev_models->matchesKey(model, layout, det_path, rec_path, choice->backend,
                                            choice->device, detector.max_side)) {
                    loaded = prev_models;
                }
            }
        }

        if (!loaded) {
            std::string resolved_det = det_path;
            std::string resolved_rec = rec_path;
            if (model != "custom") {
                if (find_lines_) st = bundledModelPath(model, "det", &resolved_det);
                if (st.ok()) st = bundledModelPath(model, "rec", &resolved_rec);
                if (!st.ok()) return st;
            }
            auto fresh = std::make_shared<LoadedModels>();
            fresh->model = model;
            fresh->layout = layout;
            fresh->det_model_path = det_path;
            fresh->rec_model_path = rec_path;
            fresh->backend_name = choice->backend;
            fresh->device = choice->device;
            fresh->max_side = detector.max_side;
            if (find_lines_) {
                st = TextDetector::loadModel(*choice, resolved_det, detector.max_side,
                                             &fresh->detector);
                if (!st.ok()) return st;
            }
            st = TextRecognizer::loadModel(*choice, resolved_rec, &fresh->recognizer);
            if (!st.ok()) return st;
            loaded = std::move(fresh);
        }

        if (find_lines_) {
            detector_.init(loaded->detector, detector.box_threshold);
        }
        st = recognizer_.init(loaded->recognizer, charset);
        if (!st.ok()) return st;
        loaded_models_ = std::move(loaded);
        return oi::Status::Ok();
    }

    oi::Status readRegion(const oi::Image& image, const oi::TextRegion& region,
                          std::vector<oi::Detection>* detections) {
        const cv::Mat full = oi::toMat(image);
        oi::TextFrame frame;
        cv::Rect used;
        if (!oi::placeTextRegion(region, full.size(), kMargin, &frame, &used)) {
            return oi::Status::Ok();
        }
        bgr_ = toBgr8(full(used), &bytes_buf_, &color_buf_);
        if (dot_pitch_ > 0.0) {
            const double sigma = kDotSmoothing * dot_pitch_;
            // 隔离边框：只用裁出来的这块，不去读外面的像素，结果和 bgr_ 是不是视图无关。
            cv::GaussianBlur(bgr_, smooth_buf_, cv::Size(), sigma, sigma,
                             cv::BORDER_REPLICATE | cv::BORDER_ISOLATED);
            bgr_ = smooth_buf_;
        }
        // 从这里起都用 bgr_ 的坐标，最后再加回 offset。
        const cv::Point2d offset(used.x, used.y);
        frame.origin -= offset;

        std::vector<TextLine> places;
        if (find_lines_) {
            cv::Mat patch = bgr_;
            if (!region.wholeImage()) {
                frame.crop(bgr_, cv::INTER_LINEAR, &patch_);
                cv::copyMakeBorder(patch_, padded_, kRegionPadding, kRegionPadding, kRegionPadding,
                                   kRegionPadding, cv::BORDER_REPLICATE);
                frame.origin = frame.toImage({-kRegionPadding, -kRegionPadding});
                patch = padded_;
            }
            const oi::Status st = detector_.detect(patch, &places);
            if (!st.ok()) return st;
            for (TextLine& place : places) {
                place.center = frame.toImage(place.center);
                place.right = frame.right * place.right.x + frame.down() * place.right.y;
            }
        } else {
            TextLine place;
            place.center =
                frame.toImage({(frame.size.width - 1) / 2.0, (frame.size.height - 1) / 2.0});
            place.right = frame.right;
            place.width = frame.size.width;
            place.height = frame.size.height;
            places.push_back(place);
        }

        for (const TextLine& place : places) {
            Line line;
            const oi::Status st = readLine(place, &line);
            if (!st.ok()) return st;
            if (line.read.text.empty() || line.read.min_score < min_score_) continue;
            oi::Detection det;
            det.class_id = 0;
            det.class_name = "text";
            det.text = std::move(line.read.text);
            det.confidence = static_cast<float>(line.read.min_score);
            oi::setTextBox(line.place.center + offset, line.place.right, line.place.width,
                           line.place.height, &det);
            detections->push_back(std::move(det));
        }
        oi::sortInReadingOrder(region.wholeImage() ? 0.0 : region.angle_deg, detections);
        return oi::Status::Ok();
    }

    oi::Status readLine(const TextLine& place, Line* out) {
        out->place = place;
        oi::Status st = readCrop(place, &out->read);
        if (!st.ok() || !read_flipped_ || out->read.min_score >= kSureScore) return st;
        // 倒着读出来的是另一串字，长短可能不一样，所以比平均分。
        Line other;
        other.place = place.flipped();
        st = readCrop(other.place, &other.read);
        if (st.ok() && other.read.mean_score > out->read.mean_score) *out = std::move(other);
        return st;
    }

    oi::Status readCrop(const TextLine& place, ReadResult* result) {
        oi::TextFrame frame;
        frame.origin = place.topLeft();
        frame.right = place.right;
        frame.size = {std::max(1, static_cast<int>(place.width)),
                      std::max(1, static_cast<int>(place.height))};
        frame.crop(bgr_, cv::INTER_CUBIC, &crop_);
        return recognizer_.read(crop_, result);
    }

    const bool fixtured_;
    const oi::Registry* registry_ = nullptr;
    const oi::IOperator* previous_ = nullptr;
    bool initialized_ = false;
    std::shared_ptr<const LoadedModels> loaded_models_;
    oi::TextRegion region_;
    std::int64_t pose_index_ = 0;
    bool find_lines_ = true;
    bool read_flipped_ = true;
    double dot_pitch_ = 0.0;
    double min_score_ = 0.3;
    TextDetector detector_;
    TextRecognizer recognizer_;

    // 热路径复用的缓冲。
    cv::Mat bytes_buf_;
    cv::Mat color_buf_;
    cv::Mat smooth_buf_;
    cv::Mat bgr_;  // 只读，可能指着输入图
    cv::Mat patch_;
    cv::Mat padded_;
    cv::Mat crop_;
};

}  // namespace
}  // namespace oi_read_ocr

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    using oi_read_ocr::ReadOcrOp;
    *out_status = registry->add(
        []() -> std::unique_ptr<oi::IOperator> { return std::make_unique<ReadOcrOp>(false); });
    if (!out_status->ok()) return;
    *out_status = registry->add(
        []() -> std::unique_ptr<oi::IOperator> { return std::make_unique<ReadOcrOp>(true); });
}
