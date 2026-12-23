// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练任务用的纯函数：任务叫什么、做到哪一步、出错的原因怎么说（docs/api/service-api.md 3.22）。

import type { TrainingJob } from "./api/types";
import { sizeText } from "./models";

// 下载、转换只能测试的权重之前，用户要勾上的那句话。
export const EVALUATION_ONLY_TEXT = "我知道它不能交付给客户，也不能用来训练要交付的模型";

// RF-DETR 能训练、转换的尺寸和输入边长（docs/prepare-models.md 第 2 节），从小到大。
export const MODEL_SIZES = [
    { task: "detect", variant: "nano", input: 384 },
    { task: "detect", variant: "small", input: 512 },
    { task: "detect", variant: "medium", input: 576 },
    { task: "detect", variant: "large", input: 704 },
    { task: "segment", variant: "seg-nano", input: 312 },
    { task: "segment", variant: "seg-small", input: 384 },
    { task: "segment", variant: "seg-medium", input: 432 },
    { task: "segment", variant: "seg-large", input: 504 },
    { task: "segment", variant: "seg-xlarge", input: 624 },
    { task: "segment", variant: "seg-2xlarge", input: 768 },
] as const;

const STAGE_TEXT: Record<string, string> = {
    prepare: "正在准备",
    download: "正在下载",
    install: "正在装包",
    train: "正在训练",
    export: "正在转换",
    evaluate: "正在验证图上算结果",
    verify: "正在检查",
};

const REASON_TEXT: Record<string, string> = {
    out_of_memory: "显存或内存不够。把批大小调小一半，或者换小一点的尺寸再试",
    disk_full: "磁盘空间不够，腾出空间再试",
    download_failed:
        "下载不了。看看这台电脑能不能上网；也可以在别的电脑上下好文件，再点“从文件导入”",
    checksum_mismatch: "文件的校验值不对：没下完整，或者不是这个文件",
    unsafe_checkpoint: "这个 .pth 里除了模型参数还有别的东西，为了安全不读",
    evaluation_only: "这是 RF-DETR 的官方权重，只能用来测试。确认只用来测试，要在转换时勾上那句话",
    dataset_invalid: "数据集有问题，看数据集的检查结果",
    environment_broken: "训练环境用不了，要重新安装",
    crashed: "训练程序中途退出了，原因看日志",
};

function requested(job: TrainingJob, field: string): string {
    const value = job.request[field];
    return typeof value === "string" ? value : "";
}

export function jobTitle(job: TrainingJob): string {
    switch (job.kind) {
        case "check_dataset":
            return `检查数据集“${requested(job, "dataset")}”`;
        case "fetch_weights": {
            const what = requested(job, "upload") === "" ? "下载权重" : "导入权重";
            return `${what} ${requested(job, "weights")}`;
        }
        case "convert":
            return `转换出模型“${requested(job, "model")}”`;
        case "train":
            return `训练模型“${requested(job, "model")}”`;
        case "install":
            return "安装训练环境";
    }
}

export function durationText(sec: number): string {
    if (sec < 60) return "不到 1 分钟";
    const minutes = Math.round(sec / 60);
    if (minutes < 60) return `约 ${minutes} 分钟`;
    const rest = minutes % 60;
    return `约 ${Math.floor(minutes / 60)} 小时${rest === 0 ? "" : ` ${rest} 分钟`}`;
}

// 正在跑的任务做到哪了，例如“正在训练，第 37 / 100 轮，还要约 31 分钟”。
export function progressText(job: TrainingJob): string {
    if (job.stopping) return "正在提前结束";
    const p = job.progress ?? {};
    const parts = [STAGE_TEXT[job.stage ?? ""] ?? "正在跑"];
    if (p.epoch !== undefined && p.epochs !== undefined) {
        parts.push(`第 ${p.epoch} / ${p.epochs} 轮`);
    }
    if (p.done_bytes !== undefined) {
        const total = p.total_bytes === undefined ? "" : ` / ${sizeText(p.total_bytes)}`;
        parts.push(sizeText(p.done_bytes) + total);
    }
    if (p.remaining_sec !== undefined) parts.push(`还要${durationText(p.remaining_sec)}`);
    return parts.join("，");
}

// 没做成的任务是怎么回事；做成了、还在跑时为 null。
export function jobFailure(job: TrainingJob): string | null {
    if (job.state === "interrupted") return "检测服务中途停了，没做完，要重新开始";
    if (job.state !== "failed") return null;
    return REASON_TEXT[job.error?.reason ?? ""] ?? `没做成：${job.error?.message ?? "原因不明"}`;
}

// 做完以后模型库里多出来的模型。
export function jobModel(job: TrainingJob): string | null {
    return job.state === "done" && typeof job.result?.model === "string" ? job.result.model : null;
}
