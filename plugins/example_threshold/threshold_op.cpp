// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 示例插件：统计高于阈值的 U8 像素个数，并按上下限判定。
// 新建 C++ 插件时，复制本目录作为起点。
#include <memory>

#include "oi/plugin_api.h"

namespace {

class ThresholdCountOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "example.threshold_count";
        i.label = "亮点计数（示例）";
        i.version = "0.1.0";
        i.license = "Apache-2.0";
        i.summary = "Count pixels brighter than a threshold (reference plugin)";
        i.inputs = {{"image", "Image", "图像"}};
        i.outputs = {{"measurements", "std::vector<Measurement>", "测量值"}};
        // 第六项起是界面用的中文名、单位等，见 oi/operator.h 的 ParamDef。
        i.params = {
            {"threshold", "Gray level, 0-255", std::int64_t{128}, 0, 255, "灰度阈值"},
            {"min_count", "Lower limit for PASS", std::int64_t{0}, 0, 0, "个数下限"},
            {"max_count", "Upper limit for PASS", std::int64_t{1} << 40, 0, 0, "个数上限"},
        };
        return i;
    }

    oi::Status init(const oi::Params& p) override {
        threshold_ = getInt(p, "threshold", 128);
        min_ = getInt(p, "min_count", 0);
        max_ = getInt(p, "max_count", std::int64_t{1} << 40);
        if (threshold_ < 0 || threshold_ > 255) {
            return {oi::StatusCode::kInvalidArgument, "threshold must be 0-255"};
        }
        return oi::Status::Ok();
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& in,
                   const std::vector<std::string>& out) override {
        if (in.size() != 1 || out.size() != 1) {
            return {oi::StatusCode::kInvalidArgument, "expects 1 input and 1 output"};
        }
        const auto* img = ctx.get<oi::Image>(in[0]);
        if (!img || img->empty()) return {oi::StatusCode::kNotFound, "no image at " + in[0]};
        if (img->depth != oi::PixelDepth::kU8 || img->channels != 1) {
            return {oi::StatusCode::kInvalidArgument, "expects single-channel U8 image"};
        }
        std::int64_t count = 0;
        for (int y = 0; y < img->height; ++y) {
            const std::uint8_t* row = img->data.get() + y * img->stride;
            for (int x = 0; x < img->width; ++x) count += row[x] > threshold_ ? 1 : 0;
        }
        oi::Measurement m;
        m.name = "bright_pixels";
        m.value = static_cast<double>(count);
        m.unit = "px";
        m.lower = static_cast<double>(min_);
        m.upper = static_cast<double>(max_);
        m.verdict = (count >= min_ && count <= max_) ? oi::Verdict::kPass : oi::Verdict::kFail;
        ctx.set(out[0], std::vector<oi::Measurement>{m});
        return oi::Status::Ok();
    }

private:
    static std::int64_t getInt(const oi::Params& p, const char* key, std::int64_t def) {
        auto it = p.find(key);
        if (it == p.end()) return def;
        const auto* v = std::get_if<std::int64_t>(&it->second);
        return v ? *v : def;
    }
    std::int64_t threshold_ = 128, min_ = 0, max_ = 0;
};

std::unique_ptr<oi::IOperator> create() { return std::make_unique<ThresholdCountOp>(); }

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    *out_status = registry->add(&create);
}
