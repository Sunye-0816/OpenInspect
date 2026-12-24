// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 插件目录（bin/plugins/）里每个算子给界面用的信息（oi/operator.h，任务 024）：
// 1. 算子、端口、参数、可选值都写了中文名（label）；
// 2. 只有会影响外部的算子（写 PLC）标了 side_effects；
// 3. 参数的可选值（choices）和插件 init() 里的检查一致：每个可选值都能通过 init()，别的值通不过。
//    要模型或模板文件才能 init() 的算子（深度学习、形状匹配、标定换算）跳过这一条。
// 退出码 = 失败的检查数。
#include <cstddef>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "oi/plugin_loader.h"
#include "oi/registry.h"

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                              \
    } while (0)

// 会影响外部的算子。新加这样的算子时加在这里。
const std::set<std::string> kSideEffectOps = {"io.modbus_tcp"};
// 有可选值、但要模型才能 init() 的算子：跳过可选值的检查。别的算子 init() 不过算失败。
const std::set<std::string> kNeedsModelOps = {"detect.rf_detr", "segment.rf_detr",
                                              "anomaly.dinomaly", "read.ocr", "read.ocr_fixtured"};

void checkLabel(const std::string& label, const std::string& what) {
    if (label.empty()) std::cerr << "  missing label: " << what << "\n";
    CHECK(!label.empty());
}

void checkLabels(const oi::OperatorInfo& info) {
    checkLabel(info.label, info.name);
    for (const auto& port : info.inputs) checkLabel(port.label, info.name + " input " + port.name);
    for (const auto& port : info.outputs) {
        checkLabel(port.label, info.name + " output " + port.name);
    }
    for (const auto& def : info.params) {
        checkLabel(def.label, info.name + " param " + def.name);
        for (const auto& choice : def.choices) {
            checkLabel(choice.label, info.name + " param " + def.name + " choice " + choice.value);
        }
    }
}

// 能通过 init() 的最少参数。
oi::Params baseParams(const std::string& op) {
    oi::Params p;
    if (op == "io.modbus_tcp") p["host"] = std::string("127.0.0.1");  // init() 不连接
    // 选了规则就要有，哪种规则都认得的写法。
    if (op == "judge.text") p["expected"] = std::string("YYYY-MM-DD");
    return p;
}

oi::Status initWith(const oi::Registry& reg, const std::string& op, const oi::Params& params) {
    std::unique_ptr<oi::IOperator> instance = reg.create(op);
    if (!instance) return {oi::StatusCode::kNotFound, "cannot create " + op};
    return instance->init(params);
}

// 返回 false 表示这个算子没法检查（没有可选值的不算）。
bool checkChoices(const oi::Registry& reg, const oi::OperatorInfo& info) {
    bool has_choices = false;
    for (const auto& def : info.params) has_choices = has_choices || !def.choices.empty();
    if (!has_choices) return true;
    const oi::Params base = baseParams(info.name);
    const oi::Status base_st = initWith(reg, info.name, base);
    if (!base_st.ok()) {
        const bool expected = kNeedsModelOps.count(info.name) > 0;
        if (expected) {
            std::cout << "  skip choices of " << info.name << ": " << base_st.message() << "\n";
        } else {
            std::cerr << "  " << info.name
                      << " fails init() with base params: " << base_st.message() << "\n";
        }
        CHECK(expected);
        return false;
    }
    for (const auto& def : info.params) {
        if (def.choices.empty()) continue;
        for (const auto& choice : def.choices) {
            oi::Params p = base;
            p[def.name] = choice.value;
            const oi::Status st = initWith(reg, info.name, p);
            if (!st.ok()) {
                std::cerr << "  " << info.name << " param " << def.name << " = \"" << choice.value
                          << "\" fails init(): " << st.message() << "\n";
            }
            CHECK(st.ok());
        }
        oi::Params p = base;
        p[def.name] = std::string("not_a_choice");
        const bool rejected = !initWith(reg, info.name, p).ok();
        if (!rejected) {
            std::cerr << "  " << info.name << " param " << def.name
                      << " accepts a value that is not in choices\n";
        }
        CHECK(rejected);
    }
    return true;
}

}  // namespace

int main() {
    oi::Registry reg;
    oi::PluginLoader loader;
    const auto failures = loader.loadDirectory(OI_TEST_PLUGIN_DIR, reg);
    for (const auto& st : failures) std::cerr << "  " << st.message() << "\n";
    CHECK(failures.empty());

    const auto infos = reg.list();
    CHECK(!infos.empty());
    std::size_t skipped = 0;
    for (const auto& info : infos) {
        checkLabels(info);
        const bool side_effects = kSideEffectOps.count(info.name) > 0;
        if (info.side_effects != side_effects) {
            std::cerr << "  " << info.name << " side_effects should be " << side_effects << "\n";
        }
        CHECK(info.side_effects == side_effects);
        if (!checkChoices(reg, info)) ++skipped;
    }
    std::cout << "checked " << infos.size() << " operator(s), skipped choices of " << skipped
              << "\n";
    if (g_failures == 0) std::cout << "all tests passed (0 failures)\n";
    return g_failures;
}
