// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 亚像素形状匹配插件（locate.shape_match）：
// 基于 shape_based_matching（line2Dup 梯度模板粗定位 + 2D 点到面 ICP 亚像素边缘精修），
// 输入待检图像与模板参数，输出按得分降序排列的 std::vector<oi::Pose2D>。

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <memory>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <string>
#include <vector>

#include "cuda_icp/icp.h"
#include "line2Dup.h"
#include "oi/cv_bridge.h"
#include "oi/cv_imgio.h"
#include "oi/plugin_api.h"

namespace {

// 不常改的参数：界面的参数面板里默认收起。
oi::ParamDef advancedParam(oi::ParamDef def) {
    def.advanced = true;
    return def;
}

constexpr const char* kClassId = "template";
constexpr double kPi = 3.14159265358979323846;
constexpr int kPyramidLevel0T = 4;
constexpr int kPyramidLevel1T = 8;
constexpr int kImageStride = 16;  // 两层金字塔（T = {4, 8}）要求图像宽高为 16 的倍数
constexpr std::size_t kMaxIcpModelPoints = 512;

struct CandidateBox {
    line2Dup::Match match;
    double coarse_x = 0.0;
    double coarse_y = 0.0;
    double angle_deg = 0.0;
    double scale = 1.0;
    cv::Rect2d box;
};

// 计算两个轴对齐矩形的交并比（IoU），用于非极大值抑制。
double computeIoU(const cv::Rect2d& a, const cv::Rect2d& b) {
    const cv::Rect2d inter = a & b;
    const double inter_area = inter.area();
    if (inter_area <= 0.0) return 0.0;
    const double union_area = a.area() + b.area() - inter_area;
    return union_area > 0.0 ? (inter_area / union_area) : 0.0;
}

// 读取 double 参数，兼容调用方以整数传入数值参数的情况；类型不匹配时返回错误。
oi::Status readDoubleParam(const oi::Params& params, const char* key, double default_val,
                           double* out) {
    auto it = params.find(key);
    if (it == params.end()) {
        *out = default_val;
        return oi::Status::Ok();
    }
    if (const auto* d = std::get_if<double>(&it->second)) {
        *out = *d;
        return oi::Status::Ok();
    }
    if (const auto* i = std::get_if<std::int64_t>(&it->second)) {
        *out = static_cast<double>(*i);
        return oi::Status::Ok();
    }
    return {oi::StatusCode::kInvalidArgument,
            std::string("parameter '") + key + "' must be numeric"};
}

// 读取整数参数，类型不匹配时返回错误。
oi::Status readIntParam(const oi::Params& params, const char* key, std::int64_t default_val,
                        std::int64_t* out) {
    auto it = params.find(key);
    if (it == params.end()) {
        *out = default_val;
        return oi::Status::Ok();
    }
    if (const auto* i = std::get_if<std::int64_t>(&it->second)) {
        *out = *i;
        return oi::Status::Ok();
    }
    return {oi::StatusCode::kInvalidArgument,
            std::string("parameter '") + key + "' must be an integer"};
}

// 读取字符串参数，类型不匹配时返回错误。
oi::Status readStringParam(const oi::Params& params, const char* key,
                           const std::string& default_val, std::string* out) {
    auto it = params.find(key);
    if (it == params.end()) {
        *out = default_val;
        return oi::Status::Ok();
    }
    if (const auto* s = std::get_if<std::string>(&it->second)) {
        *out = *s;
        return oi::Status::Ok();
    }
    return {oi::StatusCode::kInvalidArgument,
            std::string("parameter '") + key + "' must be a string"};
}

class ShapeMatchOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "locate.shape_match";
        i.label = "形状匹配定位";
        i.version = "0.1.0";
        i.license =
            "Apache-2.0 AND BSD-2-Clause AND BSD-3-Clause AND MIT AND Zlib AND MPL-2.0 AND "
            "libpng-2.0 AND IJG";
        i.summary =
            "Subpixel 2D shape-based template matching (line2Dup + ICP); "
            "(x_px, y_px) is the position of template point (w/2, h/2) in the image, "
            "angle_deg is CCW-positive in image coordinates (same as cv::getRotationMatrix2D); "
            "template point p maps to (x_px, y_px) + scale * R(angle_deg) * (p - (w/2, h/2)) "
            "where R is the rotation part of cv::getRotationMatrix2D";
        i.inputs = {{"image", "Image", "图像"}};
        i.outputs = {{"poses", "std::vector<Pose2D>", "位姿"}};
        // 第六项起是界面用的中文名、单位等，见 oi/operator.h 的 ParamDef。
        i.params = {
            {"template_path", "Template image path (UTF-8; PNG/JPEG/BMP/PGM/PPM supported)",
             std::string{}, 0.0, 0.0, "模板图"},
            {"angle_min", "Minimum rotation angle in degrees (CCW positive)", 0.0, -360.0, 360.0,
             "最小角度", "°"},
            {"angle_max", "Maximum rotation angle in degrees (CCW positive)", 0.0, -360.0, 360.0,
             "最大角度", "°"},
            advancedParam({"angle_step", "Coarse rotation step in degrees", 5.0, 0.1, 180.0,
                           "角度步长", "°"}),
            {"scale_min", "Minimum scale factor", 1.0, 0.1, 10.0, "最小缩放"},
            {"scale_max", "Maximum scale factor", 1.0, 0.1, 10.0, "最大缩放"},
            advancedParam({"scale_step", "Coarse scale step", 0.1, 0.01, 2.0, "缩放步长"}),
            {"min_score", "Minimum match similarity score (0-1)", 0.7, 0.0, 1.0, "最低分数"},
            {"max_matches", "Maximum number of matched poses to return", std::int64_t{1}, 1.0,
             1000.0, "最多个数"},
            advancedParam({"num_features", "Number of template gradient features",
                           std::int64_t{128}, 16.0, 1024.0, "特征点数"}),
            advancedParam({"weak_threshold", "Weak gradient magnitude threshold", 30.0, 1.0, 255.0,
                           "弱梯度阈值"}),
            advancedParam({"strong_threshold", "Strong gradient magnitude threshold", 60.0, 1.0,
                           255.0, "强梯度阈值"}),
            advancedParam({"nms_iou", "IoU threshold for non-maximum suppression", 0.3, 0.0, 1.0,
                           "重叠抑制阈值"}),
        };
        return i;
    }

    oi::Status init(const oi::Params& params) override {
        try {
            initialized_ = false;
            detector_.reset();
            template_infos_.clear();
            template_edge_offsets_.clear();

            std::string template_path;
            oi::Status st = readStringParam(params, "template_path", "", &template_path);
            if (!st.ok()) return st;

            st = readDoubleParam(params, "angle_min", 0.0, &angle_min_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "angle_max", 0.0, &angle_max_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "angle_step", 5.0, &angle_step_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "scale_min", 1.0, &scale_min_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "scale_max", 1.0, &scale_max_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "scale_step", 0.1, &scale_step_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "min_score", 0.7, &min_score_);
            if (!st.ok()) return st;
            st = readIntParam(params, "max_matches", 1, &max_matches_);
            if (!st.ok()) return st;
            st = readIntParam(params, "num_features", 128, &num_features_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "weak_threshold", 30.0, &weak_threshold_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "strong_threshold", 60.0, &strong_threshold_);
            if (!st.ok()) return st;
            st = readDoubleParam(params, "nms_iou", 0.3, &nms_iou_);
            if (!st.ok()) return st;

            if (angle_min_ > angle_max_ || angle_step_ <= 0.0) {
                return {oi::StatusCode::kInvalidArgument, "invalid angle range or angle_step"};
            }
            if (scale_min_ <= 0.0 || scale_min_ > scale_max_ || scale_step_ <= 0.0) {
                return {oi::StatusCode::kInvalidArgument, "invalid scale range or scale_step"};
            }
            if (min_score_ < 0.0 || min_score_ > 1.0) {
                return {oi::StatusCode::kInvalidArgument, "min_score must be in [0, 1]"};
            }
            if (max_matches_ < 1) {
                return {oi::StatusCode::kInvalidArgument, "max_matches must be >= 1"};
            }
            if (num_features_ < 16 || num_features_ > 1024) {
                return {oi::StatusCode::kInvalidArgument, "num_features must be in [16, 1024]"};
            }
            if (weak_threshold_ <= 0.0 || strong_threshold_ < weak_threshold_) {
                return {oi::StatusCode::kInvalidArgument,
                        "weak_threshold must be > 0 and <= strong_threshold"};
            }
            if (nms_iou_ < 0.0 || nms_iou_ > 1.0) {
                return {oi::StatusCode::kInvalidArgument, "nms_iou must be in [0, 1]"};
            }

            if (template_path.empty()) {
                return {oi::StatusCode::kInvalidArgument, "template_path is empty"};
            }
            cv::Mat tmpl_gray;
            // 通过 oi::readImageFile 按 UTF-8 路径读取模板图，支持 PNG/JPEG/BMP 与中文路径。
            st = oi::readImageFile(template_path, &tmpl_gray, cv::IMREAD_GRAYSCALE);
            if (!st.ok()) return st;
            if (tmpl_gray.cols < 8 || tmpl_gray.rows < 8) {
                return {oi::StatusCode::kInvalidArgument,
                        "template image is too small (minimum 8x8)"};
            }

            template_width_ = tmpl_gray.cols;
            template_height_ = tmpl_gray.rows;

            // 为模板四周补边，避免旋转和缩放后目标边缘被裁剪出图像范围。
            // 使用 BORDER_REPLICATE 填充模板图像，避免在模板边界产生虚假梯度边缘。
            const double diag = std::hypot(static_cast<double>(template_width_),
                                           static_cast<double>(template_height_));
            const int target_side = static_cast<int>(std::ceil(diag * scale_max_)) + 32;
            const int pad_x = std::max(16, (target_side - template_width_ + 1) / 2);
            const int pad_y = std::max(16, (target_side - template_height_ + 1) / 2);

            cv::Mat padded_img;
            cv::copyMakeBorder(tmpl_gray, padded_img, pad_y, pad_y, pad_x, pad_x,
                               cv::BORDER_REPLICATE);

            cv::Mat raw_mask(tmpl_gray.size(), CV_8UC1, cv::Scalar(255));
            cv::Mat padded_mask;
            cv::copyMakeBorder(raw_mask, padded_mask, pad_y, pad_y, pad_x, pad_x,
                               cv::BORDER_CONSTANT, cv::Scalar(0));

            padded_center_x_ = static_cast<double>(padded_img.cols) / 2.0;
            padded_center_y_ = static_cast<double>(padded_img.rows) / 2.0;

            shape_based_matching::shapeInfo_producer shapes(padded_img, padded_mask);
            if (std::abs(angle_max_ - angle_min_) <= 1e-6) {
                shapes.angle_range = {static_cast<float>(angle_min_)};
            } else {
                shapes.angle_range = {static_cast<float>(angle_min_),
                                      static_cast<float>(angle_max_)};
                shapes.angle_step = static_cast<float>(angle_step_);
            }
            if (std::abs(scale_max_ - scale_min_) <= 1e-6) {
                shapes.scale_range = {static_cast<float>(scale_min_)};
            } else {
                shapes.scale_range = {static_cast<float>(scale_min_),
                                      static_cast<float>(scale_max_)};
                shapes.scale_step = static_cast<float>(scale_step_);
            }
            shapes.produce_infos();

            detector_ = std::make_unique<line2Dup::Detector>(
                static_cast<int>(num_features_), std::vector<int>{kPyramidLevel0T, kPyramidLevel1T},
                static_cast<float>(weak_threshold_), static_cast<float>(strong_threshold_));

            for (const auto& info : shapes.infos) {
                const int tid =
                    detector_->addTemplate(shapes.src_of(info), kClassId, shapes.mask_of(info));
                if (tid >= 0) {
                    template_infos_.push_back(info);
                }
            }

            if (template_infos_.empty()) {
                return {oi::StatusCode::kInvalidArgument,
                        "failed to extract any valid gradient templates from template image"};
            }

            // 用与检测阶段相同的亚像素边缘提取器（Scene_edge）预先提取模板自身的亚像素边缘点，
            // 消除粗模板整像素特征量化偏差，使后续点到面 ICP 收敛到亚像素级精度。
            extractTemplateSubpixelEdges(padded_img, padded_mask);

            initialized_ = true;
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown error during shape_match init"};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& input_keys,
                   const std::vector<std::string>& output_keys) override {
        try {
            if (!initialized_ || !detector_) {
                return {oi::StatusCode::kFailedPrecondition,
                        "locate.shape_match must be initialized before run"};
            }
            if (input_keys.size() != 1 || output_keys.size() != 1) {
                return {oi::StatusCode::kInvalidArgument, "expects 1 input and 1 output"};
            }

            const auto* img = ctx.get<oi::Image>(input_keys[0]);
            if (!img || img->empty()) {
                return {oi::StatusCode::kNotFound, "no image at " + input_keys[0]};
            }
            if (img->depth != oi::PixelDepth::kU8 || (img->channels != 1 && img->channels != 3)) {
                return {oi::StatusCode::kInvalidArgument,
                        "expects U8 1-channel or 3-channel image"};
            }

            // 零拷贝包装输入图像；三通道图转灰度用于统一边缘提取与匹配。
            const cv::Mat view = oi::toMat(*img);
            cv::Mat gray_ref;
            if (view.channels() == 3) {
                cv::cvtColor(view, gray_ref, cv::COLOR_BGR2GRAY);
            } else {
                gray_ref = view;
            }

            // line2Dup 要求图像宽高为 16 的倍数且内存连续。
            // 仅在右侧与底部做 BORDER_REPLICATE 补边，保持原图像素坐标系 (x, y) 不发生平移。
            const int pad_right = (kImageStride - (gray_ref.cols % kImageStride)) % kImageStride;
            const int pad_bottom = (kImageStride - (gray_ref.rows % kImageStride)) % kImageStride;
            cv::Mat work_img;
            if (pad_right > 0 || pad_bottom > 0) {
                cv::copyMakeBorder(gray_ref, work_img, 0, pad_bottom, 0, pad_right,
                                   cv::BORDER_REPLICATE);
            } else if (!gray_ref.isContinuous()) {
                work_img = gray_ref.clone();
            } else {
                work_img = gray_ref;
            }

            const std::vector<std::string> class_ids{kClassId};
            // line2Dup 内部相似度阈值为 0~100，外部参数 min_score_ 为 0~1。
            std::vector<line2Dup::Match> raw_matches =
                detector_->match(work_img, static_cast<float>(min_score_ * 100.0), class_ids);

            if (raw_matches.empty()) {
                ctx.set(output_keys[0], std::vector<oi::Pose2D>{});
                return oi::Status::Ok();
            }

            std::sort(raw_matches.begin(), raw_matches.end());

            // 基于粗匹配目标中心框做非极大值抑制，保留得分最高的前 max_matches_ 个候选目标。
            std::vector<CandidateBox> selected;
            selected.reserve(static_cast<std::size_t>(max_matches_));
            for (const auto& m : raw_matches) {
                if (m.template_id < 0 ||
                    static_cast<std::size_t>(m.template_id) >= template_infos_.size()) {
                    continue;
                }
                const auto& templ_pyr = detector_->getTemplates(kClassId, m.template_id);
                if (templ_pyr.empty()) continue;

                const auto& info = template_infos_[static_cast<std::size_t>(m.template_id)];
                const double coarse_x =
                    static_cast<double>(m.x - templ_pyr[0].tl_x) + padded_center_x_;
                const double coarse_y =
                    static_cast<double>(m.y - templ_pyr[0].tl_y) + padded_center_y_;
                const double box_w = static_cast<double>(template_width_) * info.scale;
                const double box_h = static_cast<double>(template_height_) * info.scale;
                const cv::Rect2d box(coarse_x - box_w * 0.5, coarse_y - box_h * 0.5, box_w, box_h);

                bool suppressed = false;
                for (const auto& kept : selected) {
                    if (computeIoU(box, kept.box) > nms_iou_) {
                        suppressed = true;
                        break;
                    }
                }
                if (!suppressed) {
                    selected.push_back(CandidateBox{m, coarse_x, coarse_y,
                                                    static_cast<double>(info.angle),
                                                    static_cast<double>(info.scale), box});
                    if (static_cast<std::int64_t>(selected.size()) >= max_matches_) {
                        break;
                    }
                }
            }

            if (selected.empty()) {
                ctx.set(output_keys[0], std::vector<oi::Pose2D>{});
                return oi::Status::Ok();
            }

            // 仅在每个候选周围的局部 ROI 上构建亚像素边缘距离场（Scene_edge）并做 ICP 精修，
            // 使精修耗时与内存占用仅随候选数量变化，不再随整张图像尺寸增长。
            const double half_diag = 0.5 * std::hypot(static_cast<double>(template_width_),
                                                      static_cast<double>(template_height_));
            const double max_rot_shift =
                half_diag * scale_max_ * std::sin(0.5 * angle_step_ * kPi / 180.0);
            const float base_max_dist_diff =
                std::clamp(static_cast<float>(max_rot_shift + 4.0), 4.0f, 12.0f);

            const cuda_icp::ICPConvergenceCriteria criteria(1e-5f, 1e-5f, 50);

            std::vector<::Vec2f> pcd_buffer;
            std::vector<::Vec2f> normal_buffer;
            std::vector<oi::Pose2D> poses;
            poses.reserve(selected.size());
            for (const auto& cand : selected) {
                poses.push_back(refineCandidate(cand, work_img, base_max_dist_diff, criteria,
                                                pcd_buffer, normal_buffer));
            }

            ctx.set(output_keys[0], std::move(poses));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown error during shape_match run"};
        }
    }

private:
    // 提取模板图像内部的亚像素边缘点，保存为相对 padded_center 的偏移量。
    void extractTemplateSubpixelEdges(const cv::Mat& padded_img, const cv::Mat& padded_mask) {
        Scene_edge tmpl_scene;
        std::vector<::Vec2f> pcd_buf;
        std::vector<::Vec2f> normal_buf;
        // max_dist_diff = 0.0f 使 pcd_buf 仅保留真实边缘像素上的亚像素点，不做邻域膨胀。
        tmpl_scene.init_Scene_edge_cpu(padded_img, pcd_buf, normal_buf, 0.0f);

        std::vector<cv::Point2d> all_pts;
        for (int r = 0; r < padded_img.rows; ++r) {
            const auto* mask_row = padded_mask.ptr<std::uint8_t>(r);
            for (int c = 0; c < padded_img.cols; ++c) {
                if (mask_row[c] == 0) continue;
                const ::Vec2f& p = pcd_buf[static_cast<std::size_t>(c) +
                                           static_cast<std::size_t>(r) *
                                               static_cast<std::size_t>(padded_img.cols)];
                if (p.x >= 0.0f && p.y >= 0.0f) {
                    all_pts.emplace_back(static_cast<double>(p.x) - padded_center_x_,
                                         static_cast<double>(p.y) - padded_center_y_);
                }
            }
        }

        if (all_pts.size() <= kMaxIcpModelPoints) {
            template_edge_offsets_ = std::move(all_pts);
            return;
        }
        // 点数过多时均匀下采样，保证 ICP 速度同时覆盖轮廓各方向。
        template_edge_offsets_.reserve(kMaxIcpModelPoints);
        const double step =
            static_cast<double>(all_pts.size()) / static_cast<double>(kMaxIcpModelPoints);
        for (std::size_t i = 0; i < kMaxIcpModelPoints; ++i) {
            const std::size_t idx = std::min(
                all_pts.size() - 1, static_cast<std::size_t>(static_cast<double>(i) * step));
            template_edge_offsets_.push_back(all_pts[idx]);
        }
    }

    // 仅在单个粗匹配候选周围的局部 ROI 上构建边缘场并执行 2D 点到面 ICP 精修，返回全图坐标系位姿。
    oi::Pose2D refineCandidate(const CandidateBox& cand, const cv::Mat& work_img,
                               float base_max_dist_diff,
                               const cuda_icp::ICPConvergenceCriteria& criteria,
                               std::vector<::Vec2f>& pcd_buffer,
                               std::vector<::Vec2f>& normal_buffer) const {
        oi::Pose2D pose;
        pose.x_px = cand.coarse_x;
        pose.y_px = cand.coarse_y;
        pose.angle_deg = cand.angle_deg;
        pose.scale = cand.scale;
        pose.score = static_cast<double>(cand.match.similarity) / 100.0;
        pose.has_physical = false;

        // 计算旋转缩放后模板的轴对齐外接框，并在四周留出 ICP 搜索半径、邻域膨胀边界及滤波余量。
        const double hw = 0.5 * static_cast<double>(template_width_) * cand.scale;
        const double hh = 0.5 * static_cast<double>(template_height_) * cand.scale;
        const double angle_rad = cand.angle_deg * kPi / 180.0;
        const double abs_cos = std::abs(std::cos(angle_rad));
        const double abs_sin = std::abs(std::sin(angle_rad));
        const double rot_hw = abs_cos * hw + abs_sin * hh;
        const double rot_hh = abs_sin * hw + abs_cos * hh;

        const int pad_dist = static_cast<int>(std::ceil(base_max_dist_diff));
        const int margin = 2 * pad_dist + 8;

        const int x0 = std::max(0, static_cast<int>(std::floor(cand.coarse_x - rot_hw)) - margin);
        const int y0 = std::max(0, static_cast<int>(std::floor(cand.coarse_y - rot_hh)) - margin);
        const int x1 =
            std::min(work_img.cols, static_cast<int>(std::ceil(cand.coarse_x + rot_hw)) + margin);
        const int y1 =
            std::min(work_img.rows, static_cast<int>(std::ceil(cand.coarse_y + rot_hh)) + margin);
        if (x1 <= x0 || y1 <= y0) {
            return pose;
        }

        const cv::Rect roi(x0, y0, x1 - x0, y1 - y0);
        const double ox = static_cast<double>(roi.x);
        const double oy = static_cast<double>(roi.y);
        const double local_coarse_x = cand.coarse_x - ox;
        const double local_coarse_y = cand.coarse_y - oy;
        const double roi_w = static_cast<double>(roi.width);
        const double roi_h = static_cast<double>(roi.height);

        const float max_roi_radius =
            std::max(1.0f, static_cast<float>(std::min(roi.width, roi.height)) * 0.25f);
        const float roi_max_dist_diff = std::min(base_max_dist_diff, max_roi_radius);

        Scene_edge scene;
        scene.init_Scene_edge_cpu(work_img(roi), pcd_buffer, normal_buffer, roi_max_dist_diff);

        std::vector<::Vec2f> model_pcd;
        if (!template_edge_offsets_.empty()) {
            // 将模板亚像素边缘按粗匹配旋转角（OpenCV 逆时针为正）和缩放映射到 ROI 局部坐标系。
            const double rad = -cand.angle_deg * kPi / 180.0;
            const double cos_a = std::cos(rad);
            const double sin_a = std::sin(rad);
            model_pcd.reserve(template_edge_offsets_.size());
            for (const auto& off : template_edge_offsets_) {
                const double rx = cand.scale * (cos_a * off.x - sin_a * off.y);
                const double ry = cand.scale * (sin_a * off.x + cos_a * off.y);
                const double lx = local_coarse_x + rx;
                const double ly = local_coarse_y + ry;
                // 过滤落在裁剪后 ROI 外的点，避免边缘目标把负坐标传入 Scene_edge::query。
                if (lx >= 0.0 && lx < roi_w && ly >= 0.0 && ly < roi_h) {
                    model_pcd.emplace_back(static_cast<float>(lx), static_cast<float>(ly));
                }
            }
        } else {
            // 回退路径：若模板边缘未能提取出亚像素点，则使用粗模板特征点执行 ICP。
            const auto& templ = detector_->getTemplates(kClassId, cand.match.template_id)[0];
            model_pcd.reserve(templ.features.size());
            for (const auto& feat : templ.features) {
                const double lx = static_cast<double>(feat.x + cand.match.x) - ox;
                const double ly = static_cast<double>(feat.y + cand.match.y) - oy;
                if (lx >= 0.0 && lx < roi_w && ly >= 0.0 && ly < roi_h) {
                    model_pcd.emplace_back(static_cast<float>(lx), static_cast<float>(ly));
                }
            }
        }

        if (model_pcd.size() < 3) {
            return pose;
        }

        const cuda_icp::RegistrationResult reg =
            cuda_icp::ICP2D_Point2Plane_cpu(model_pcd, scene, criteria);

        const auto& h = reg.transformation_;
        const double refined_local_x = static_cast<double>(h[0][0]) * local_coarse_x +
                                       static_cast<double>(h[0][1]) * local_coarse_y +
                                       static_cast<double>(h[0][2]);
        const double refined_local_y = static_cast<double>(h[1][0]) * local_coarse_x +
                                       static_cast<double>(h[1][1]) * local_coarse_y +
                                       static_cast<double>(h[1][2]);
        const double refined_x = refined_local_x + ox;
        const double refined_y = refined_local_y + oy;
        // ICP 变换矩阵旋转角（图像坐标系顺时针为正）取反后叠加到 OpenCV 逆时针角。
        const double delta_cw_rad =
            std::atan2(static_cast<double>(h[1][0]), static_cast<double>(h[0][0]));
        const double refined_angle = cand.angle_deg - delta_cw_rad * 180.0 / kPi;

        if (reg.fitness_ >= 0.1f && std::isfinite(refined_x) && std::isfinite(refined_y) &&
            std::isfinite(refined_angle)) {
            pose.x_px = refined_x;
            pose.y_px = refined_y;
            pose.angle_deg = refined_angle;
        }
        return pose;
    }

    bool initialized_ = false;
    double angle_min_ = 0.0;
    double angle_max_ = 0.0;
    double angle_step_ = 5.0;
    double scale_min_ = 1.0;
    double scale_max_ = 1.0;
    double scale_step_ = 0.1;
    double min_score_ = 0.7;
    std::int64_t max_matches_ = 1;
    std::int64_t num_features_ = 128;
    double weak_threshold_ = 30.0;
    double strong_threshold_ = 60.0;
    double nms_iou_ = 0.3;

    int template_width_ = 0;
    int template_height_ = 0;
    double padded_center_x_ = 0.0;
    double padded_center_y_ = 0.0;

    std::unique_ptr<line2Dup::Detector> detector_;
    std::vector<shape_based_matching::shapeInfo_producer::Info> template_infos_;
    std::vector<cv::Point2d> template_edge_offsets_;
};

std::unique_ptr<oi::IOperator> create() { return std::make_unique<ShapeMatchOp>(); }

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    *out_status = registry->add(&create);
}
