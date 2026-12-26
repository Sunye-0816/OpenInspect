// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练任务用的纯函数：任务叫什么、做到哪一步、出错的原因怎么说（docs/api/service-api.md 3.22）。

import type {
    DatasetInfo,
    ModelInfo,
    TrainingEnvironment,
    TrainingJob,
    TrainingSetupCheck,
    TrainOptions,
    TrainRequest,
    WeightsInfo,
} from "./api/types";
import { modelNameError, sizeText } from "./models";

// 下载、转换只能测试的权重之前，用户要勾上的那句话。
export const EVALUATION_ONLY_TEXT = "我知道它不能交付给客户，也不能用来训练要交付的模型";

// RF-DETR 能训练、转换的尺寸，从小到大：输入边长和跑一张图大约几毫秒（docs/prepare-models.md 第 2 节，在苹果
// M2 的处理器上测的，没测过的为 null）。
export const MODEL_SIZES = [
    { task: "detect", variant: "nano", input: 384, ms: 111 },
    { task: "detect", variant: "small", input: 512, ms: null },
    { task: "detect", variant: "medium", input: 576, ms: 274 },
    { task: "detect", variant: "large", input: 704, ms: null },
    { task: "segment", variant: "seg-nano", input: 312, ms: 170 },
    { task: "segment", variant: "seg-small", input: 384, ms: 237 },
    { task: "segment", variant: "seg-medium", input: 432, ms: 330 },
    { task: "segment", variant: "seg-large", input: 504, ms: 470 },
    { task: "segment", variant: "seg-xlarge", input: 624, ms: 830 },
    { task: "segment", variant: "seg-2xlarge", input: 768, ms: 1500 },
] as const;

// D-FINE 只能训练，不能从检查点转换：输入固定 640 × 640，毫秒数是苹果 M2 上 ONNX Runtime 的均值。
export const DFINE_SIZES = [
    { variant: "d-fine-nano", input: 640, ms: 38 },
    { variant: "d-fine-small", input: 640, ms: 110 },
] as const;

// 缺陷检测的尺寸：Dinomaly 是编码器大小，patchcore-small 是良品比对，输入边长另外选；
// 毫秒数是输入 392 时测的，也在苹果 M2 的处理器上。
export const ANOMALY_SIZES = [
    { variant: "small", ms: 242 },
    { variant: "base", ms: 768 },
    { variant: "large", ms: null },
    { variant: "patchcore-small", ms: 179 },
] as const;

export function isDFine(name: string): boolean {
    return name.startsWith("d-fine-");
}

export function isPatchCore(name: string): boolean {
    return name.startsWith("patchcore-");
}

// 任务和尺寸对应的 model.json architecture（接口文档 3.22）。
export function modelArchitecture(task: string, variant: string): string {
    if (task === "anomaly") {
        return isPatchCore(variant) ? variant : `dinomaly-${variant}`;
    }
    return isDFine(variant) ? variant : `rf-detr-${variant}`;
}

// 检测、分割从头训练默认用的初始权重 ID（接口文档 3.21）。
export function defaultInitWeights(variant: string): string {
    return isDFine(variant) ? `${variant}-coco` : "dinov2-small";
}

// 尺寸给界面看的名字：缺陷检测和 D-FINE 标明算法，RF-DETR 照原样。
export function variantText(task: string, variant: string): string {
    if (task === "anomaly") {
        return isPatchCore(variant)
            ? `良品比对 ${variant.slice("patchcore-".length)}`
            : `Dinomaly ${variant}`;
    }
    return isDFine(variant) ? `D-FINE ${variant.slice("d-fine-".length)}` : variant;
}

export const DEFAULT_OPTIONS: TrainOptions = {
    batch_size: 8,
    val_ratio: 0.2,
    seed: 0,
    device: "auto",
    epochs: 100,
    lr: 0.0001,
    flip: true,
    val_dataset: null,
    max_steps: 5000,
    size: 392,
};

// 只留这种任务和尺寸有的选项。
export function optionsFor(
    task: TrainRequest["task"],
    variant: string,
    { epochs, lr, flip, val_dataset, max_steps, size, ...common }: TrainOptions,
): Partial<TrainOptions> {
    if (task === "anomaly") {
        if (isPatchCore(variant)) {
            const { batch_size, seed, device } = common;
            return { batch_size, seed, device, size };
        }
        return { ...common, max_steps, size };
    }
    return { ...common, epochs, lr, flip, val_dataset };
}

// 从头训练这个尺寸要先下好的权重。
export function initialWeights(
    weights: readonly WeightsInfo[],
    task: string,
    variant: string,
): WeightsInfo | null {
    const target =
        task === "anomaly" && isPatchCore(variant)
            ? variant.slice("patchcore-".length)
            : isDFine(variant) || task === "anomaly"
              ? variant
              : null;
    return (
        weights.find((w) => w.use === "init" && w.tasks.includes(task) && w.variant === target) ??
        null
    );
}

// 新模型默认的名字：“零件A-第3版”，比已有的大一版。
export function nextModelName(dataset: string, models: readonly ModelInfo[]): string {
    const prefix = `${dataset}-第`;
    let last = 0;
    for (const { name } of models) {
        const version = /^(\d{1,6})版$/.exec(
            name.startsWith(prefix) ? name.slice(prefix.length) : "",
        );
        if (version !== null) last = Math.max(last, Number(version[1]));
    }
    return `${prefix}${last + 1}版`;
}

// 能接着训练的模型：任务、结构和尺寸一样，还带着检查点。
export function continuable(
    models: readonly ModelInfo[],
    task: string,
    variant: string,
): ModelInfo[] {
    const architecture = modelArchitecture(task, variant);
    return models.filter(
        (m) => m.can_continue && m.meta?.task === task && m.meta.architecture === architecture,
    );
}

// 训练的参数哪里不对，都对时为 null。范围同服务（接口文档 3.22）。
export function trainProblem(request: TrainRequest): string | null {
    const { epochs, batch_size, lr, val_ratio, val_dataset, seed, max_steps, size } = {
        ...DEFAULT_OPTIONS,
        ...request.options,
    };
    const whole = (n: number, min: number, max: number) =>
        Number.isInteger(n) && n >= min && n <= max;
    if (request.dataset === "") return "还没选数据集";
    if (!whole(epochs, 1, 10000)) return "轮数要是 1 到 10000 的整数";
    if (!whole(max_steps, 1, 1000000)) return "步数要是 1 到 1000000 的整数";
    if (!whole(size / 14, 8, 72)) return "输入边长要是 112 到 1008 之间 14 的倍数";
    if (!whole(batch_size, 1, 256)) return "批大小要是 1 到 256 的整数";
    if (!(lr > 0 && lr < 1)) return "学习率要大于 0、小于 1";
    if (!(val_ratio > 0 && val_ratio < 1)) return "验证用的图要多于 0%、少于 100%";
    if (val_dataset === request.dataset) return "验证用的数据集不能和训练的是同一个";
    if (!whole(seed, 0, 2 ** 31 - 1)) return "随机种子要是不小于 0 的整数";
    const wrong = modelNameError(request.model);
    return wrong === null ? null : `名字${wrong}`;
}

// 单独选的验证数据集和训练的对不上的地方，对得上时为 null。
export function valDatasetProblem(
    task: TrainRequest["task"],
    train: DatasetInfo,
    val: DatasetInfo,
): string | null {
    const classes = (d: DatasetInfo) =>
        (d.summary?.classes ?? []).filter((c) => c.objects > 0).map((c) => c.name);
    const known = classes(train);
    const unknown = classes(val).filter((name) => !known.includes(name));
    if (unknown.length > 0) {
        return `验证用的数据集里有“${unknown.join("”、“")}”，训练的数据集里没有这个类别。两边的类别名要一样`;
    }
    return task === "segment" && val.summary?.has_polygons !== true
        ? "验证用的数据集只标了框，训练分割要标轮廓"
        : null;
}

const STAGE_TEXT: Record<string, string> = {
    prepare: "正在准备",
    download: "正在下载",
    install: "正在装包",
    train: "正在训练",
    label: "正在自动标",
    export: "正在转换",
    evaluate: "正在验证图上算结果",
    verify: "正在检查",
};

export const JOB_STATE_TEXT: Record<TrainingJob["state"], string> = {
    running: "正在训练",
    done: "做完了",
    failed: "没做成",
    cancelled: "取消了",
    interrupted: "中断了",
};

const REASON_TEXT: Record<string, string> = {
    out_of_memory: "显存或内存不够。把批大小调小一半，或者换小一点的尺寸再试",
    disk_full: "磁盘空间不够，腾出空间再试",
    download_failed:
        "下载不了。看看这台电脑能不能上网；也可以在别的电脑上下好文件，再点“从文件导入”",
    checksum_mismatch: "文件的校验值不对：没下完整，或者不是这个文件",
    unsafe_checkpoint: "这个 .pth 里除了模型参数还有别的东西，为了安全不读",
    wrong_variant: "这个 .pth 是别的尺寸的模型，换成训练时用的那个尺寸",
    evaluation_only: "这是 RF-DETR 的官方权重，只能用来测试。确认只用来测试，要在转换时勾上那句话",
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
        case "prelabel":
            return `自动标“${requested(job, "dataset")}”`;
    }
}

// 做完的任务有什么要说的。
export function jobResult(job: TrainingJob): string {
    if (job.kind !== "prelabel") return "做完了";
    const { images, objects } = job.result ?? {};
    return images === 0
        ? "什么都没找到。换一个英文叫法，或者把把握调低，再试一次"
        : `在 ${images} 张图里找到 ${objects} 个目标。到“数据集”里点“标注”，一张一张确认`;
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
    const patchcore = job.kind === "train" && isPatchCore(requested(job, "variant"));
    const stage =
        patchcore && job.stage === "train"
            ? "正在记良品的特征"
            : patchcore && job.stage === "evaluate"
              ? "正在给每张图算分数"
              : (STAGE_TEXT[job.stage ?? ""] ?? "正在跑");
    const parts = [stage];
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
    const reason = job.error?.reason ?? "";
    if (job.kind === "install" && reason === "download_failed") {
        return "下载断了。再装一次会接着下；一直不行就换一个下载来源，或者填上网用的代理";
    }
    if (job.kind === "prelabel" && reason === "out_of_memory") {
        return "显存或内存不够。关掉别的程序再试，还不行就换一台内存大的电脑";
    }
    const message = job.error?.message ?? "原因不明";
    // 能开始训练的数据集都检查通过了，检查结果里看不到这里的问题。
    if (reason === "dataset_invalid") {
        return `数据集用不了：${message}。图片、标注改过的话，到“数据集”里重新检查一遍`;
    }
    return REASON_TEXT[reason] ?? `没做成：${message}`;
}

// 训练曲线上的点：第几轮（缺陷检测是第几步）和那时的值。没有值的跳过。
export interface CurvePoint {
    x: number;
    y: number;
}

export function curve(job: TrainingJob | null, field: "loss" | "val_ap50"): CurvePoint[] {
    return (job?.history ?? []).flatMap((row) => {
        const x = row.epoch ?? row.step;
        const y = row[field];
        return typeof x === "number" && typeof y === "number" ? [{ x, y }] : [];
    });
}

// 装训练环境以前查出来的，一条一句；ok 为 false 的是要留意的。
export function setupNotes(check: TrainingSetupCheck): { ok: boolean; text: string }[] {
    const notes = check.gpus.map(({ name, driver, problem }) => {
        switch (problem) {
            case null:
                return { ok: true, text: `用显卡训练：${name}（驱动 ${driver}）` };
            case "driver_too_old":
                return {
                    ok: false,
                    text: `${name} 的驱动 ${driver} 太旧，要 580 以上。先到 NVIDIA 网站更新驱动，再来安装`,
                };
            case "not_supported":
                return { ok: false, text: `${name} 太旧，现在的 PyTorch 不支持` };
        }
    });
    if (notes.length === 0) notes.push({ ok: false, text: "没有找到 NVIDIA 显卡" });
    if (check.device === "cpu") {
        notes.push({ ok: false, text: "现在装的话只能用处理器训练，能用但慢很多" });
    }
    const space = `大约要占 ${sizeText(check.needed_bytes)}，这个盘还剩 ${sizeText(check.free_bytes)}`;
    const enough = check.free_bytes >= check.needed_bytes;
    notes.push({ ok: enough, text: enough ? space : `${space}，不够，换一个盘或者腾出空间` });
    notes.push(
        check.network === "ok"
            ? { ok: true, text: "下载的网站连得上" }
            : {
                  ok: false,
                  text: "下载的网站连不上：换一个下载来源，或者填上网用的代理，再检查一次",
              },
    );
    return notes;
}

// 训练环境现在能不能用，能用时为 null；action 是管理员能点的按钮。
export function environmentNote(
    env: TrainingEnvironment | null,
): { text: string; action: string | null } | null {
    switch (env?.state) {
        case "unavailable":
            return { text: "训练和转换请到装了训练环境的电脑上做。", action: null };
        case "not_installed":
            return {
                text: "这台电脑还没装训练环境，现在只能管理模型。",
                action: "安装训练环境",
            };
        case "outdated":
            return { text: "软件升级过，训练环境要更新才能用。", action: "更新训练环境" };
        case "broken":
            return {
                text: `训练环境用不了，要重新安装（${env.error?.message ?? "原因不明"}）。`,
                action: "重新安装训练环境",
            };
        default:
            return null;
    }
}

// 跑了多久；还在跑时算到 now。
export function elapsedText(job: TrainingJob, now: number): string {
    const end = job.finished_at === null ? now : Date.parse(job.finished_at);
    return durationText(Math.max(0, (end - Date.parse(job.started_at)) / 1000));
}

// 做完以后模型库里多出来的模型。
export function jobModel(job: TrainingJob): string | null {
    return job.state === "done" && typeof job.result?.model === "string" ? job.result.model : null;
}
