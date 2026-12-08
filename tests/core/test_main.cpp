// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 零依赖的测试程序。退出码 = 失败的检查数。
#include <cstring>
#include <iostream>

#include "oi/calibration.h"  // 先检查契约头文件能编译，实现和测试在任务 006 的后续 PR 里
#include "oi/license_policy.h"
#include "oi/plugin_loader.h"

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

class FakeOp : public oi::IOperator {
public:
    static std::string license;
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = "test.fake_" + license;
        i.license = license;
        return i;
    }
    oi::Status init(const oi::Params&) override { return oi::Status::Ok(); }
    oi::Status run(oi::Context&, const std::vector<std::string>&,
                   const std::vector<std::string>&) override {
        return oi::Status::Ok();
    }
};
std::string FakeOp::license;
std::unique_ptr<oi::IOperator> makeFake() { return std::make_unique<FakeOp>(); }

void testLicensePolicy() {
    using oi::evaluateLicense;
    using oi::LicenseDecision;
    CHECK(evaluateLicense("Apache-2.0") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("BSD-2-Clause") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("MIT AND BSD-3-Clause") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("GPL-3.0-only OR MIT") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("LGPL-2.1-or-later") == LicenseDecision::kAllowedDynamicOnly);
    CHECK(evaluateLicense("AGPL-3.0-only") == LicenseDecision::kDenied);
    CHECK(evaluateLicense("GPL-3.0-or-later") == LicenseDecision::kDenied);
    CHECK(evaluateLicense("CC-BY-NC-SA-4.0") == LicenseDecision::kDenied);
    CHECK(evaluateLicense("Apache-2.0 AND AGPL-3.0-only") == LicenseDecision::kDenied);
    CHECK(evaluateLicense("") == LicenseDecision::kDenied);
    CHECK(evaluateLicense("LicenseRef-Roboflow-PML-1.0") == LicenseDecision::kDenied);
    // OpenCV 的 PNG、JPEG 编解码库，以及形状匹配插件要声明的组合许可证。
    CHECK(evaluateLicense("libpng-2.0") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("IJG AND BSD-3-Clause AND Zlib") == LicenseDecision::kAllowed);
    CHECK(evaluateLicense("Apache-2.0 AND BSD-2-Clause AND BSD-3-Clause AND MIT AND Zlib AND "
                          "MPL-2.0") == LicenseDecision::kAllowed);
}

void testContext() {
    oi::Context ctx;
    ctx.set("a.count", std::int64_t{42});
    CHECK(ctx.has("a.count"));
    CHECK(ctx.get<std::int64_t>("a.count") != nullptr);
    CHECK(*ctx.get<std::int64_t>("a.count") == 42);
    CHECK(ctx.get<double>("a.count") == nullptr);  // 类型不对
    CHECK(ctx.get<std::int64_t>("missing") == nullptr);
    CHECK(ctx.find("a.count") != nullptr && ctx.find("a.count")->index() == 2);
    CHECK(ctx.find("missing") == nullptr);
}

void testRegistryLicenseGate() {
    oi::Registry reg;
    FakeOp::license = "Apache-2.0";
    CHECK(reg.add(&makeFake).ok());
    CHECK(reg.add(&makeFake).code() == oi::StatusCode::kAlreadyExists);
    FakeOp::license = "AGPL-3.0-only";
    CHECK(reg.add(&makeFake).code() == oi::StatusCode::kPermissionDenied);
    CHECK(reg.list().size() == 1);
}

void testPluginDirectoryScan() {
#ifdef OI_TEST_PLUGIN_DIR
    // 用来发现构建（oi_add_plugin）和加载器之间的文件名不一致。
    oi::Registry reg;
    oi::PluginLoader loader;
    auto failures = loader.loadDirectory(OI_TEST_PLUGIN_DIR, reg);
    for (const auto& st : failures) std::cerr << st.message() << "\n";
    CHECK(failures.empty());
    CHECK(reg.create("example.threshold_count") != nullptr);
#endif
}

void testPluginLoad() {
#ifdef OI_TEST_PLUGIN_PATH
    oi::Registry reg;
    oi::PluginLoader loader;
    oi::Status st = loader.load(OI_TEST_PLUGIN_PATH, reg);
    if (!st.ok()) std::cerr << st.message() << "\n";
    CHECK(st.ok());
    auto op = reg.create("example.threshold_count");
    CHECK(op != nullptr);
    if (!op) return;
    CHECK(op->init({{"threshold", std::int64_t{100}}, {"max_count", std::int64_t{10}}}).ok());

    oi::Image img = oi::Image::allocate(8, 4, 1, oi::PixelDepth::kU8);
    for (int i = 0; i < 6; ++i) img.data[i] = 200;  // 6 个亮像素
    oi::Context ctx;
    ctx.set("cam.image", img);
    CHECK(op->run(ctx, {"cam.image"}, {"thr.measurements"}).ok());
    const auto* ms = ctx.get<std::vector<oi::Measurement>>("thr.measurements");
    CHECK(ms != nullptr && ms->size() == 1);
    if (ms && !ms->empty()) {
        CHECK(ms->front().value == 6.0);
        CHECK(ms->front().verdict == oi::Verdict::kPass);
    }
#endif
}
}  // namespace

int main() {
    testLicensePolicy();
    testContext();
    testRegistryLicenseGate();
    testPluginLoad();
    testPluginDirectoryScan();
    std::cout << (g_failures == 0 ? "all tests passed" : "FAILED") << " (" << g_failures
              << " failures)\n";
    return g_failures;
}
