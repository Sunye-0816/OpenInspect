// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 显卡加速（docs/api/service-api.md 3.25）用的纯函数：状态、检查的每一步怎么说，出了问题该怎么办。

import type {
    Acceleration,
    GpuCheck,
    GpuCheckRequest,
    GpuCheckStep,
    ModelInfo,
    StationRun,
} from "./api/types";
import { sizeText } from "./models";

export const GPU_BACKEND = "infer.tensorrt";

// 检查速度用的选项：跑多少次，或者连续跑多久。
export const CHECK_LENGTHS: { id: string; text: string; request: GpuCheckRequest }[] = [
    { id: "100", text: "跑 100 次", request: { runs: 100 } },
    { id: "1000", text: "跑 1000 次", request: { runs: 1000 } },
    { id: "10min", text: "连续跑 10 分钟", request: { minutes: 10 } },
    { id: "30min", text: "连续跑 30 分钟，看稳不稳", request: { minutes: 30 } },
    { id: "120min", text: "连续跑 2 小时，看稳不稳", request: { minutes: 120 } },
];
// 用样图、运行记录来比时，最多拿最近的这么多张。
export const MAX_CHECK_IMAGES = 20;

export interface StateNote {
    level: "ok" | "off" | "warn";
    text: string;
}

export function stateNote(a: Acceleration): StateNote {
    const warn = (text: string): StateNote => ({ level: "warn", text });
    switch (a.state) {
        case "on":
            return { level: "ok", text: "已打开：流程里的模型在显卡上跑。" };
        case "off":
            return {
                level: "off",
                text: a.check_needed
                    ? "没打开，模型在 CPU 上跑。先在下面选一个模型做显卡检查，通过以后才能打开。"
                    : "没打开，模型在 CPU 上跑。显卡检查通过了，可以打开。",
            };
        case "not_installed":
            return { level: "off", text: "有能用的显卡，还没装 NVIDIA 的运行库。" };
        case "outdated":
            return warn("软件升级过，要装新版本的运行库。现在模型在 CPU 上跑。");
        case "broken":
            return warn("运行库的文件缺了或者变了，要重新装。现在模型在 CPU 上跑。");
        case "no_gpu":
            return warn(`${gpuProblem(a)}现在模型在 CPU 上跑。`);
        case "unavailable":
            return warn("这台电脑没装显卡加速。");
    }
}

// 显卡为什么用不了，带句号。
function gpuProblem({ gpu }: Acceleration): string {
    switch (gpu?.problem) {
        case "driver_too_old":
            return `${gpu.name} 的驱动 ${gpu.driver} 太旧，到 NVIDIA 网站更新驱动以后再来。`;
        case "not_supported":
            return `${gpu.name} 太旧，要 GTX 16、RTX 20 系列或者更新的显卡。`;
        default:
            return "没有找到 NVIDIA 显卡：看看显卡插好没有、驱动装了没有。";
    }
}

// 选来装的文件是不是要的那个，是时为 null。内容由服务核对。
export function runtimeFileProblem(
    a: Acceleration,
    file: { name: string; size: number },
): string | null {
    const p = a.package;
    if (p === null || file.size === p.size_bytes) return null;
    return (
        `这不是要的文件，或者没下完：要 ${p.file}，${sizeText(p.size_bytes)}，` +
        `选的 ${file.name} 是 ${sizeText(file.size)}`
    );
}

// 能做显卡检查的模型。
export function checkableModels(models: readonly ModelInfo[]): ModelInfo[] {
    return models.filter(
        (m) => m.problem === null && ["detect", "segment", "anomaly"].includes(m.meta?.task ?? ""),
    );
}

export const STEP_TEXT: Record<GpuCheckStep["id"], string> = {
    gpu: "找显卡，看驱动版本",
    runtime: "加载运行库",
    compute: "在显卡上算一道小题",
    load: "为这块显卡准备模型",
    compare: "和 CPU 的结果比",
    speed: "反复跑，记用时",
};

export const STEP_STATE_TEXT: Record<GpuCheckStep["state"], string> = {
    pending: "等着",
    running: "正在做",
    ok: "通过",
    failed: "没通过",
    skipped: "没做",
};

const REASON_TEXT: Record<string, string> = {
    no_gpu: "没有找到 NVIDIA 显卡。看看显卡插好没有、驱动装了没有",
    driver_too_old: "驱动太旧，到 NVIDIA 网站更新驱动以后再检查",
    not_supported: "这块显卡太旧，要 GTX 16、RTX 20 系列或者更新的",
    runtime_missing: "还没装这个版本的运行库，请管理员先装",
    runtime_broken: "运行库的文件坏了，请管理员重新装",
    gpu_not_accessible: "找到了显卡，但是检测服务用不了它。重启电脑再试，还不行就重装显卡驱动",
    out_of_memory: "显存不够。关掉别的用显卡的程序再试，或者换小一点的模型",
    model_not_supported: "这个模型在显卡上跑不了，照旧用 CPU 跑",
    mismatch: "显卡算的结果和 CPU 差得太多，不能用。更新显卡驱动再试，还不行就照旧用 CPU 跑",
    gpu_failed: "显卡跑到一半出错。看看温度、供电和驱动，重启电脑再试",
};

// 没通过的那一步为什么、怎么办；没有时为 null。
export function checkFailure(check: GpuCheck): string | null {
    const error = check.steps.find((s) => s.state === "failed")?.error;
    if (error == null) return null;
    return REASON_TEXT[error.reason ?? ""] ?? `没通过：${error.message}`;
}

export const CHECK_STATE_TEXT: Record<GpuCheck["state"], string> = {
    running: "正在检查",
    passed: "通过",
    failed: "没通过",
    cancelled: "取消了",
};

// 比出来差多少，一句话。
export function compareText({ compare: c }: GpuCheck): string | null {
    if (c === null) return null;
    const images = `${c.generated ? "软件自己生成的" : ""} ${c.images} 张图`.trim();
    const number = (v: number | null, digits: number) => (v === null ? "—" : v.toFixed(digits));
    if (c.targets === null) {
        return `${images}：分数最多差 ${number(c.max_score_diff, 4)}，热力图最多差 ${number(c.max_map_diff, 4)}`;
    }
    if (c.targets === 0) return `${images}：两边都没有找到目标`;
    const lost = c.unmatched === null || c.unmatched === 0 ? "都对得上" : `${c.unmatched} 个对不上`;
    return (
        `${images}，${c.targets} 个目标${lost}：` +
        `框最多差 ${number(c.max_box_diff_px, 2)} 像素，分数最多差 ${number(c.max_score_diff, 4)}`
    );
}

// 一个工位的模型在哪跑，运行画面上的小标签；没有用模型、没装显卡加速时为 null。
export function deviceLabel(
    station: StationRun,
    acceleration: Acceleration | null,
): { text: string; detail: string; warn: boolean } | null {
    const { backends } = station;
    if (backends.length === 0) return null;
    const detail = backends.map((b) => `${b.node}：${b.backend}`).join("\n");
    const gpu = backends.filter((b) => b.backend === GPU_BACKEND).length;
    if (gpu === backends.length) return { text: "显卡", detail, warn: false };
    if (gpu > 0) return { text: "显卡 + CPU", detail, warn: false };
    // 只有本来该用显卡的才提醒：打开了，或者装好以后显卡不见了。
    const expected =
        acceleration?.state === "on" ||
        (acceleration?.state === "no_gpu" && acceleration.runtime !== null);
    return expected ? { text: "CPU", detail, warn: true } : null;
}
