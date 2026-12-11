// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标定换算插件 calib.to_world：按标定文件把位姿的像素坐标换算成测量平面上的毫米坐标，
// 填写 Pose2D 的 x_mm、y_mm 和 has_physical。标定文件格式和测量平面坐标系见 docs/ARCHITECTURE.md。
// 只依赖核心（oi/calibration.h），不需要 OpenCV。
#include <cmath>
#include <exception>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "oi/calibration.h"
#include "oi/plugin_api.h"

namespace {

class ToWorldOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "calib.to_world";
        i.label = "位姿换算到毫米";
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary =
            "Fill x_mm, y_mm and has_physical of each pose from the calibration file "
            "calibration_path (pixel to measurement plane, see docs/ARCHITECTURE.md); "
            "the image must have the calibration's image size and, when both are set, "
            "its camera_id; angle_deg stays an image angle; a pixel whose line of sight "
            "has no solution gets has_physical = false and NaN millimetres";
        i.inputs = {{"image", "Image", "图像"}, {"poses", "std::vector<Pose2D>", "位姿"}};
        i.outputs = {{"poses", "std::vector<Pose2D>", "位姿（带毫米）"}};
        // 第六项起是界面用的中文名、单位等，见 oi/operator.h 的 ParamDef。
        i.params = {
            {"calibration_path",
             "Calibration file (relative paths are resolved against the flow file's directory)",
             std::string(), 0, 0, "标定文件"},
        };
        return i;
    }

    oi::Status init(const oi::Params& params) override {
        try {
            loaded_ = false;
            const auto it = params.find("calibration_path");
            if (it == params.end()) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'calibration_path' is required"};
            }
            const auto* path = std::get_if<std::string>(&it->second);
            if (path == nullptr) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'calibration_path' must be a string"};
            }
            if (path->empty()) {
                return {oi::StatusCode::kInvalidArgument,
                        "parameter 'calibration_path' is required"};
            }
            oi::CameraCalibration calib;
            const oi::Status st = oi::loadCalibrationFile(*path, &calib);
            if (!st.ok()) return {st.code(), "parameter 'calibration_path': " + st.message()};
            calib_ = std::move(calib);
            loaded_ = true;
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, std::string("calib.to_world init: ") + e.what()};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        try {
            if (!loaded_) {
                return {oi::StatusCode::kFailedPrecondition,
                        "calib.to_world must be initialized before run"};
            }
            if (in.size() != 2 || out.size() != 1) {
                return {oi::StatusCode::kInvalidArgument,
                        "expects 2 inputs (image, poses) and 1 output"};
            }
            const auto* img = ctx.get<oi::Image>(in[0]);
            if (img == nullptr || img->empty()) {
                return {oi::StatusCode::kNotFound, "no image at " + in[0]};
            }
            const auto* poses = ctx.get<std::vector<oi::Pose2D>>(in[1]);
            if (poses == nullptr) return {oi::StatusCode::kNotFound, "no poses at " + in[1]};
            // 防止拿错标定：图像尺寸必须与标定时相同；相机 ID 都不为空时必须相同。
            if (img->width != calib_.image_width || img->height != calib_.image_height) {
                return {oi::StatusCode::kInvalidArgument,
                        "image size " + std::to_string(img->width) + "x" +
                            std::to_string(img->height) + " does not match the calibration (" +
                            std::to_string(calib_.image_width) + "x" +
                            std::to_string(calib_.image_height) + ")"};
            }
            if (!img->camera_id.empty() && !calib_.camera_id.empty() &&
                img->camera_id != calib_.camera_id) {
                return {oi::StatusCode::kInvalidArgument,
                        "image camera_id \"" + img->camera_id +
                            "\" does not match the calibration's camera_id \"" + calib_.camera_id +
                            "\""};
            }
            std::vector<oi::Pose2D> result(*poses);
            for (oi::Pose2D& pose : result) {
                oi::Point2D mm;
                if (std::isfinite(pose.x_px) && std::isfinite(pose.y_px) &&
                    oi::pixelToPlane(calib_, {pose.x_px, pose.y_px}, &mm)) {
                    pose.x_mm = mm.x;
                    pose.y_mm = mm.y;
                    pose.has_physical = true;
                } else {
                    pose.x_mm = std::numeric_limits<double>::quiet_NaN();
                    pose.y_mm = std::numeric_limits<double>::quiet_NaN();
                    pose.has_physical = false;
                }
            }
            ctx.set(out[0], std::move(result));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, std::string("calib.to_world run: ") + e.what()};
        }
    }

private:
    oi::CameraCalibration calib_;
    bool loaded_ = false;
};

std::unique_ptr<oi::IOperator> create() { return std::make_unique<ToWorldOp>(); }

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    *out_status = registry->add(&create);
}
