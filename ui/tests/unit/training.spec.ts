// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { expect, test } from "@playwright/test";
import type { DatasetInfo, ModelInfo, TrainingJob, TrainRequest } from "../../src/api/types";
import {
    continuable,
    curve,
    DEFAULT_OPTIONS,
    defaultInitWeights,
    DFINE_SIZES,
    durationText,
    elapsedText,
    environmentNote,
    initialWeights,
    jobFailure,
    jobModel,
    jobResult,
    jobTitle,
    MODEL_SIZES,
    modelArchitecture,
    nextModelName,
    optionsFor,
    progressText,
    trainProblem,
    valDatasetProblem,
    variantText,
} from "../../src/training";

function job(more: Partial<TrainingJob>): TrainingJob {
    return {
        id: 1,
        kind: "train",
        state: "running",
        request: { kind: "train", model: "零件A-第3版" },
        started_by: "eng",
        started_at: "2026-12-24T10:30:00.000+08:00",
        finished_at: null,
        stage: "train",
        progress: {},
        stopping: false,
        error: null,
        result: null,
        ...more,
    };
}

test("任务的名字", () => {
    expect(jobTitle(job({}))).toBe("训练模型“零件A-第3版”");
    const fetch = { kind: "fetch_weights", weights: "dinov2-small" };
    expect(jobTitle(job({ kind: "fetch_weights", request: fetch }))).toBe("下载权重 dinov2-small");
    expect(
        jobTitle(job({ kind: "fetch_weights", request: { ...fetch, upload: "8c1f4be27a905d36" } })),
    ).toBe("导入权重 dinov2-small");
    expect(jobTitle(job({ kind: "check_dataset", request: { dataset: "零件A" } }))).toBe(
        "检查数据集“零件A”",
    );
    expect(jobTitle(job({ kind: "prelabel", request: { dataset: "零件A" } }))).toBe(
        "自动标“零件A”",
    );
});

test("进度：知道什么写什么", () => {
    expect(progressText(job({ stage: "prepare" }))).toBe("正在准备");
    expect(progressText(job({ stage: "以后加的" }))).toBe("正在跑");
    expect(progressText(job({ progress: { epoch: 37, epochs: 100, remaining_sec: 1860 } }))).toBe(
        "正在训练，第 37 / 100 轮，还要约 31 分钟",
    );
    expect(progressText(job({ stage: "download", progress: { done_bytes: 5 * 1024 ** 2 } }))).toBe(
        "正在下载，5.0 MB",
    );
    const patchcore = { kind: "train", task: "anomaly", variant: "patchcore-small" };
    expect(progressText(job({ request: patchcore, progress: { remaining_sec: 120 } }))).toBe(
        "正在记良品的特征，还要约 2 分钟",
    );
    expect(progressText(job({ stage: "evaluate", request: patchcore }))).toBe("正在给每张图算分数");
    expect(progressText(job({ stage: "export", request: patchcore }))).toBe("正在转换");
    expect(
        progressText(job({ request: { kind: "train", task: "anomaly", variant: "small" } })),
    ).toBe("正在训练");
    expect(
        progressText(
            job({
                stage: "evaluate",
                request: { kind: "train", task: "anomaly", variant: "small" },
            }),
        ),
    ).toBe("正在验证图上算结果");
    expect(progressText(job({ stopping: true }))).toBe("正在提前结束");
});

test("自动标做完说找到几个，内存不够时不说批大小", () => {
    const label = (more: Partial<TrainingJob>) => job({ kind: "prelabel", state: "done", ...more });
    expect(jobResult(job({ state: "done" }))).toBe("做完了");
    expect(jobResult(label({ result: { images: 12, objects: 30 } }))).toContain(
        "在 12 张图里找到 30 个目标",
    );
    expect(jobResult(label({ result: { images: 0, objects: 0 } }))).toContain("什么都没找到");
    const error = { code: "Internal", reason: "out_of_memory", message: "" };
    expect(jobFailure(label({ state: "failed", error }))).not.toContain("批大小");
});

test("还要多久", () => {
    expect(durationText(20)).toBe("不到 1 分钟");
    expect(durationText(60)).toBe("约 1 分钟");
    expect(durationText(3590)).toBe("约 1 小时");
    expect(durationText(5400)).toBe("约 1 小时 30 分钟");
});

test("没做成的原因：认识的写怎么办，不认识的照原样", () => {
    expect(jobFailure(job({}))).toBeNull();
    expect(jobFailure(job({ state: "done" }))).toBeNull();
    const failed = (reason: string | undefined) =>
        jobFailure(job({ state: "failed", error: { code: "Internal", reason, message: "boom" } }));
    expect(failed("out_of_memory")).toContain("批大小");
    expect(failed("new_reason")).toBe("没做成：boom");
    expect(failed(undefined)).toBe("没做成：boom");
    expect(failed("dataset_invalid")).toContain("数据集用不了：boom。");
    expect(jobFailure(job({ state: "interrupted" }))).toContain("重新开始");
});

test("做完以后的模型", () => {
    expect(jobModel(job({ state: "done", result: { model: "零件A-第3版" } }))).toBe("零件A-第3版");
    expect(jobModel(job({ state: "done", result: { weights: "dinov2-small" } }))).toBeNull();
    expect(jobModel(job({}))).toBeNull();
});

function model(name: string, more: object = {}): ModelInfo {
    return { name, can_continue: true, meta: META, ...more } as unknown as ModelInfo;
}

const META = { task: "detect", architecture: "rf-detr-nano" };

test("新模型的名字比已有的大一版", () => {
    expect(nextModelName("零件A", [])).toBe("零件A-第1版");
    const names = [
        "零件A-第2版",
        "零件A-第10版",
        "零件A-第x版",
        "零件AB-第99版",
        "零件A-第11版备份",
    ];
    expect(
        nextModelName(
            "零件A",
            names.map((n) => model(n)),
        ),
    ).toBe("零件A-第11版");
});

test("能接着训练的模型：任务、结构和尺寸要一样，还要有检查点", () => {
    const models = [
        model("能"),
        model("没有检查点", { can_continue: false }),
        model("读不了", { meta: null }),
        model("分割", { meta: { task: "segment", architecture: "rf-detr-nano" } }),
        model("小号", { meta: { task: "detect", architecture: "rf-detr-small" } }),
        model("dfine-n", { meta: { task: "detect", architecture: "d-fine-nano" } }),
        model("dfine-s", { meta: { task: "detect", architecture: "d-fine-small" } }),
    ];
    expect(continuable(models, "detect", "nano").map((m) => m.name)).toEqual(["能"]);
    expect(continuable(models, "detect", "d-fine-nano").map((m) => m.name)).toEqual(["dfine-n"]);
    expect(continuable(models, "detect", "d-fine-small").map((m) => m.name)).toEqual(["dfine-s"]);
});

test("训练的参数：范围和服务一样", () => {
    const request: TrainRequest = {
        kind: "train",
        model: "零件A-第1版",
        task: "detect",
        variant: "nano",
        dataset: "零件A",
        init: { weights: "dinov2-small" },
        options: DEFAULT_OPTIONS,
    };
    expect(trainProblem(request)).toBeNull();
    expect(trainProblem({ ...request, dataset: "" })).toContain("数据集");
    expect(trainProblem({ ...request, model: "a/b" })).toContain("名字");
    const bad = {
        epochs: [0, 10001, 1.5, NaN],
        batch_size: [0, 257, NaN],
        lr: [0, 1, NaN],
        val_ratio: [0, 1, NaN],
        seed: [-1, 0.5, NaN],
        val_dataset: ["零件A"],
        max_steps: [0, 1000001, NaN],
        size: [98, 400, 1022, NaN],
    };
    for (const [key, values] of Object.entries(bad)) {
        for (const value of values) {
            const options = { ...DEFAULT_OPTIONS, [key]: value };
            expect(trainProblem({ ...request, options }), `${key}=${value}`).not.toBeNull();
        }
    }
});

test("单独选的验证数据集：类别、标法要和训练的对得上", () => {
    const labeled = (classes: Record<string, number>, has_polygons = true): DatasetInfo => ({
        name: "零件A",
        kind: "labeled",
        labeled_here: false,
        state: "ready",
        size_bytes: 1,
        time: "2026-12-24T10:20:00.000+08:00",
        summary: {
            images: 20,
            good_images: 1,
            has_polygons,
            classes: Object.entries(classes).map(([name, objects]) => ({
                name,
                objects,
                images: 1,
            })),
        },
        problem_count: 0,
    });
    const train = labeled({ 划痕: 9, 压伤: 5 });
    expect(valDatasetProblem("segment", train, labeled({ 划痕: 3 }))).toBeNull();
    // 只在类别表里、没有标过的不算。
    expect(valDatasetProblem("detect", train, labeled({ 划痕: 3, 脏污: 0 }))).toBeNull();
    expect(valDatasetProblem("detect", train, labeled({ 划痕: 3, 脏污: 1, scratch: 2 }))).toContain(
        "“脏污”、“scratch”",
    );
    expect(valDatasetProblem("detect", train, labeled({ 划痕: 3 }, false))).toBeNull();
    expect(valDatasetProblem("segment", train, labeled({ 划痕: 3 }, false))).toContain("轮廓");
});

test("每种任务只带自己的选项；权重按任务和尺寸找；尺寸名字", () => {
    const common = ["batch_size", "val_ratio", "seed", "device"];
    expect(Object.keys(optionsFor("anomaly", "small", DEFAULT_OPTIONS))).toEqual([
        ...common,
        "max_steps",
        "size",
    ]);
    expect(Object.keys(optionsFor("anomaly", "patchcore-small", DEFAULT_OPTIONS))).toEqual([
        "batch_size",
        "seed",
        "device",
        "size",
    ]);
    expect(optionsFor("detect", "nano", DEFAULT_OPTIONS)).not.toHaveProperty("size");
    expect(optionsFor("segment", "seg-nano", DEFAULT_OPTIONS).epochs).toBe(100);

    // 先选 Dinomaly 把步数填错，换成良品比对时不带 max_steps，能通过检查。
    const badSteps = { ...DEFAULT_OPTIONS, max_steps: 0 };
    const anomalyBase = {
        kind: "train" as const,
        model: "外观-第1版",
        task: "anomaly" as const,
        dataset: "外观",
    };
    expect(
        trainProblem({
            ...anomalyBase,
            variant: "small",
            options: optionsFor("anomaly", "small", badSteps),
        }),
    ).toContain("步数");
    expect(
        trainProblem({
            ...anomalyBase,
            variant: "patchcore-small",
            options: optionsFor("anomaly", "patchcore-small", badSteps),
        }),
    ).toBeNull();

    expect(variantText("anomaly", "small")).toBe("Dinomaly small");
    expect(variantText("anomaly", "base")).toBe("Dinomaly base");
    expect(variantText("anomaly", "patchcore-small")).toBe("良品比对 small");
    expect(variantText("detect", "nano")).toBe("nano");
    expect(variantText("detect", "d-fine-nano")).toBe("D-FINE nano");
    expect(variantText("detect", "d-fine-small")).toBe("D-FINE small");
    expect(variantText("segment", "seg-small")).toBe("seg-small");
    expect(defaultInitWeights("nano")).toBe("dinov2-small");
    expect(defaultInitWeights("d-fine-nano")).toBe("d-fine-nano-coco");
    expect(defaultInitWeights("d-fine-small")).toBe("d-fine-small-coco");
    expect(modelArchitecture("detect", "nano")).toBe("rf-detr-nano");
    expect(modelArchitecture("detect", "d-fine-nano")).toBe("d-fine-nano");
    expect(modelArchitecture("anomaly", "patchcore-small")).toBe("patchcore-small");
    // 转换对话框用 MODEL_SIZES，里面不能有 D-FINE。
    expect(MODEL_SIZES.some((s) => s.variant.startsWith("d-fine-"))).toBe(false);
    expect(DFINE_SIZES.map((s) => [s.variant, s.input, s.ms])).toEqual([
        ["d-fine-nano", 640, 38],
        ["d-fine-small", 640, 110],
    ]);

    const weights = (
        id: string,
        use: "init" | "convert",
        tasks: string[],
        variant: string | null,
    ) => ({
        id,
        use,
        tasks,
        variant,
        license: "Apache-2.0",
        evaluation_only: use === "convert",
        url: "https://example.com",
        download_url: "https://example.com/a",
        size_bytes: null,
        state: "ready" as const,
    });
    const all = [
        weights("官方", "convert", ["detect"], "nano"),
        weights("骨干", "init", ["detect", "segment"], null),
        weights("d-fine-nano-coco", "init", ["detect"], "d-fine-nano"),
        weights("d-fine-small-coco", "init", ["detect"], "d-fine-small"),
        weights("小", "init", ["anomaly"], "small"),
        weights("大", "init", ["anomaly"], "large"),
    ];
    expect(initialWeights(all, "detect", "nano")?.id).toBe("骨干");
    expect(initialWeights(all, "segment", "seg-nano")?.id).toBe("骨干");
    expect(initialWeights(all, "detect", "d-fine-nano")?.id).toBe("d-fine-nano-coco");
    expect(initialWeights(all, "detect", "d-fine-small")?.id).toBe("d-fine-small-coco");
    expect(initialWeights(all, "anomaly", "large")?.id).toBe("大");
    expect(initialWeights(all, "anomaly", "patchcore-small")?.id).toBe("小");
    expect(initialWeights(all, "anomaly", "base")).toBeNull();
});

test("曲线上的点：没有值的轮跳过", () => {
    const history = [
        { epoch: 1, loss: 14.2, val_ap50: null },
        { epoch: 2, val_ap50: 0.5 },
        { epoch: 3, loss: 8, val_ap50: 0.6 },
    ];
    expect(curve(job({ history }), "loss")).toEqual([
        { x: 1, y: 14.2 },
        { x: 3, y: 8 },
    ]);
    expect(curve(job({ history }), "val_ap50").map((p) => p.x)).toEqual([2, 3]);
    expect(curve(job({}), "loss")).toEqual([]);
    expect(curve(null, "loss")).toEqual([]);
    expect(curve(job({ history: [{ step: 25, loss: 0.9 }] }), "loss")).toEqual([{ x: 25, y: 0.9 }]);
});

test("跑了多久", () => {
    const now = Date.parse("2026-12-24T12:00:00.000+08:00");
    expect(elapsedText(job({}), now)).toBe("约 1 小时 30 分钟");
    const finished_at = "2026-12-24T10:40:00.000+08:00";
    expect(elapsedText(job({ state: "done", finished_at }), now)).toBe("约 10 分钟");
});

test("训练环境的说明和按钮", () => {
    const env = {
        error: null,
        dir: "D:/Training",
        free_bytes: 0,
        versions: {},
        devices: [],
        gpu_error: null,
        source: null,
    };
    expect(environmentNote(null)).toBeNull();
    expect(environmentNote({ ...env, state: "ready" })).toBeNull();
    expect(environmentNote({ ...env, state: "unavailable" })?.action).toBeNull();
    expect(environmentNote({ ...env, state: "outdated" })?.action).toBe("更新训练环境");
    const broken = { code: "NotFound", message: "no python" };
    expect(environmentNote({ ...env, state: "broken", error: broken })?.text).toContain(
        "（no python）",
    );
});
