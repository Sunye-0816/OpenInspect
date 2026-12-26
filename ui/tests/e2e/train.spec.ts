// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页的训练：填参数、下载 DINOv2、停止运行再训练、看曲线和日志、提前结束、看结果、接着训练、没做成
// 时改了参数再来，只用良品图训练缺陷检测。用真服务，训练程序是假的（oi_fake_child）。

import { expect, type Page, test } from "@playwright/test";
import { watchPolicyViolations } from "./pages";
import { TestStation } from "./station";

const META = {
    task: "detect",
    architecture: "rf-detr-nano",
    license: "Apache-2.0",
    source: "界面测试写的，不是真模型",
    input_width: 384,
    input_height: 384,
    input_channels: 3,
    color: "rgb",
    resize: "stretch",
    mean: [0.485, 0.456, 0.406],
    std: [0.229, 0.224, 0.225],
    classes: ["划痕", "压伤"],
    schema_version: 2,
};
const REPORT = {
    suggested_threshold: 0.43,
    classes: [
        { class: "划痕", objects: 36, found: 34, missed: 2, false_alarms: 1, ap50: 0.93 },
        { class: "压伤", objects: 8, found: 8, missed: 0, false_alarms: 0, ap50: 0.99 },
    ],
    problem_images: [
        { image: "images/0007.png", missed: ["划痕", "划痕"], false_alarms: [] },
        { image: "images/0031.png", missed: [], false_alarms: ["划痕"] },
    ],
};
const BOXES = {
    images: 212,
    good_images: 20,
    skipped_images: 0,
    has_polygons: false,
    classes: [{ name: "划痕", objects: 180, images: 96 }],
};
const OUTPUTS = [
    { write: "model.onnx", text: "onnx" },
    { write: "checkpoint.pth", text: "checkpoint" },
    { write: "train_report.json", text: JSON.stringify(REPORT) },
];
const modelFile = (name: string) => ({
    write: "model.json",
    text: JSON.stringify({ ...META, name }),
});
const DONE = { say: { type: "result", result: {} } };

let station: TestStation;
let token: string;

const bar = (page: Page) => page.getByTestId("training-bar");
const detail = (page: Page) => page.getByTestId("train-detail");
const dialog = (page: Page) => page.getByRole("dialog", { name: "开始训练" });
const dataset = (page: Page) => dialog(page).getByRole("combobox", { name: /^数据集/ });

async function openTraining(page: Page) {
    await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
    await page.goto(station.url());
    await page.getByRole("button", { name: "模型", exact: true }).click();
    await page.getByRole("tab", { name: "训练", exact: true }).click();
}

test.beforeEach(async () => {
    station = await TestStation.start();
    await station.installTraining();
    token = await station.login();
});

test.afterEach(async () => {
    await station.dispose();
});

test("从头训练：下载 DINOv2，停止运行再开始，看曲线，提前结束，看结果，再接着训练", async ({
    page,
}) => {
    const violations = watchPolicyViolations(page);
    await station.addDataset("零件A", BOXES, token);
    await station.control("start", token);
    await openTraining(page);
    await expect(page.getByTestId("no-training")).toBeVisible();

    // DINOv2 还没下载：在对话框里点一下就下载。
    await page.getByRole("button", { name: "开始训练" }).click();
    await expect(dialog(page)).toContainText("还没下载 DINOv2（84.2 MB）");
    await expect(dialog(page).getByRole("button", { name: "停止运行并开始训练" })).toBeDisabled();
    station.setTrainingScript([{ write: "dinov2-small.safetensors", text: "weights" }, DONE]);
    await dialog(page).getByRole("button", { name: "现在下载" }).click();
    await expect(dialog(page)).toBeHidden();
    await expect(bar(page)).toContainText("下载权重 dinov2-small");
    await bar(page).getByRole("button", { name: "知道了" }).click();

    station.setTrainingScript([
        { log: "epoch 1 done\n" },
        { say: { type: "history", epoch: 1, loss: 14.2, val_ap50: 0.31 } },
        { say: { type: "history", epoch: 2, loss: 9.6, val_ap50: 0.58 } },
        { say: { type: "history", epoch: 3, loss: 8.1, val_ap50: 0.55 } },
        {
            say: {
                type: "progress",
                stage: "train",
                fraction: 0.06,
                epoch: 4,
                epochs: 50,
                remaining_sec: 1860,
            },
        },
        { wait: "stop" },
        ...OUTPUTS,
        modelFile("零件A-第1版"),
        DONE,
    ]);
    await page.getByRole("button", { name: "开始训练" }).click();
    await dataset(page).selectOption("零件A");
    await expect(dialog(page).getByLabel("模型的名字")).toHaveValue("零件A-第1版");
    await expect(dialog(page).getByLabel("分割（画轮廓）")).toBeDisabled(); // 只标了框
    const submit = dialog(page).getByRole("button", { name: "停止运行并开始训练" });
    await dialog(page).getByLabel("轮数").fill("");
    await submit.click();
    await expect(dialog(page).getByRole("alert")).toHaveText("轮数要是 1 到 10000 的整数");
    await dialog(page).getByLabel("轮数").fill("50");
    await dialog(page).getByText("更多参数").click();
    await dialog(page).getByLabel("批大小").fill("4");
    await dialog(page).getByLabel("留出多少").fill("25");
    await submit.click();
    await page
        .getByTestId("confirm-dialog")
        .getByRole("button", { name: "停止运行并开始训练" })
        .click();
    await expect(dialog(page)).toBeHidden();

    await expect(page.getByTestId("train-progress")).toHaveText(
        "正在训练，第 4 / 50 轮，还要约 31 分钟",
    );
    await expect(detail(page)).toContainText("50 轮，批大小 4");
    await expect(
        page.getByRole("img", {
            name: "准确度（AP50，越高越好）：第 3 轮 0.55，最好 0.58（第 2 轮）",
        }),
    ).toBeVisible();
    const loss = page.getByRole("img", { name: "损失（越低越好）：第 3 轮 8.1" });
    await expect(loss).toBeVisible();
    await loss.hover({ position: { x: 5, y: 40 } });
    await expect(detail(page)).toContainText("第 1 轮 14.2");
    await expect(page.getByTestId("job-log")).toContainText("epoch 1 done");
    await expect(page.getByRole("button", { name: "开始训练" })).toBeDisabled();

    await detail(page).getByRole("button", { name: "提前结束" }).click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "提前结束" }).click();
    await expect(page.getByTestId("trainings")).toContainText("做完了");
    await detail(page).getByRole("button", { name: "看模型" }).click();
    const model = page.getByRole("complementary", { name: "模型详情" });
    await expect(model).toContainText("零件A-第1版");
    await model.getByText("有漏检、误报的验证图（2 张）").click();
    await expect(model).toContainText("images/0007.png漏 2 个划痕");
    await expect(model).toContainText("images/0031.png误报 1 个划痕");

    // 接着上一版训练；检测已经停了，按钮不再提停止运行。
    await page.getByRole("tab", { name: "训练", exact: true }).click();
    await page.getByRole("button", { name: "开始训练" }).click();
    await dataset(page).selectOption("零件A");
    await expect(dialog(page).getByLabel("模型的名字")).toHaveValue("零件A-第2版");
    await dialog(page).getByLabel("从哪开始").selectOption("零件A-第1版");
    station.setTrainingScript([{ wait: "never" }]);
    await dialog(page).getByRole("button", { name: "开始训练" }).click();
    await expect(detail(page).getByRole("heading", { name: "零件A-第2版" })).toBeVisible();
    await expect(detail(page)).toContainText("从哪开始零件A-第1版");
    expect(violations).toEqual([]);
});

test("没有数据集时说先加；没做成的说明怎么办，改了参数再训练", async ({ page }) => {
    await openTraining(page);
    await page.getByRole("button", { name: "开始训练" }).click();
    await expect(dialog(page)).toContainText("还没有能用的数据集");
    await dialog(page).getByRole("button", { name: "取消" }).click();

    await station.addDataset("零件B", { ...BOXES, has_polygons: true }, token);
    const other = [{ name: "脏污", objects: 9, images: 9 }];
    await station.addDataset("验证图", { ...BOXES, has_polygons: true, classes: other }, token);
    station.setTrainingScript([{ write: "dinov2-small.safetensors", text: "weights" }, DONE]);
    await station.startJob({ kind: "fetch_weights", weights: "dinov2-small" }, token);
    await expect(bar(page)).toContainText("下载权重 dinov2-small");
    await bar(page).getByRole("button", { name: "知道了" }).click();
    station.setTrainingScript([
        {
            say: {
                type: "error",
                code: "Internal",
                reason: "out_of_memory",
                message: "CUDA out of memory",
            },
        },
        { exit: 1 },
    ]);
    await page.getByRole("button", { name: "开始训练" }).click();
    await dataset(page).selectOption("零件B");
    await dialog(page).getByLabel("分割（画轮廓）").check();
    await dialog(page).getByLabel("尺寸").selectOption("seg-small");
    await dialog(page).getByLabel("轮数").fill("30");
    // 单独选的验证数据集里有训练集没有的类别：开始以前就说。
    await dialog(page).getByText("更多参数").click();
    await dialog(page).getByLabel("验证用的图").selectOption("验证图");
    await dialog(page).getByRole("button", { name: "开始训练" }).click();
    await expect(dialog(page).getByRole("alert")).toContainText("里有“脏污”");
    await dialog(page).getByLabel("验证用的图").selectOption("");
    await dialog(page).getByRole("button", { name: "开始训练" }).click();
    await expect(detail(page)).toContainText("批大小");
    await expect(page.getByTestId("trainings")).toContainText("没做成");
    await expect(detail(page)).toContainText("显存");

    await detail(page).getByRole("button", { name: "改参数再训练" }).click();
    await expect(dataset(page)).toHaveValue("零件B");
    await expect(dialog(page).getByLabel("分割（画轮廓）")).toBeChecked();
    await expect(dialog(page).getByLabel("尺寸")).toHaveValue("seg-small");
    await expect(dialog(page).getByLabel("轮数")).toHaveValue("30");
    // 没做成就没占名字。
    await expect(dialog(page).getByLabel("模型的名字")).toHaveValue("零件B-第1版");
});

test("缺陷检测：选良品图的数据集就换过去，按步数训练，看能不能分开", async ({ page }) => {
    await station.addDataset("零件A", BOXES, token);
    await station.addDataset("外观", { images: 34, good_images: 30, defect_images: 4 }, token);
    await station.addDataset("只有良品", { images: 30, good_images: 30, defect_images: 0 }, token);
    station.setTrainingScript([{ write: "dinov2-reg-small.safetensors", text: "weights" }, DONE]);
    await openTraining(page);
    await page.getByRole("button", { name: "开始训练" }).click();
    const kind = (name: string) => dialog(page).getByLabel(name);
    await dataset(page).selectOption("只有良品");
    await expect(kind("缺陷检测")).toBeChecked();
    await expect(kind("检测（画框）")).toBeDisabled();
    await expect(dialog(page)).toContainText("这个数据集没有缺陷图");
    await expect(dialog(page).getByLabel("从哪开始")).toHaveCount(0);
    await dataset(page).selectOption("零件A");
    await expect(kind("检测（画框）")).toBeChecked();
    await expect(kind("缺陷检测")).toBeDisabled();
    await dataset(page).selectOption("外观");
    await expect(dialog(page)).not.toContainText("这个数据集没有缺陷图");
    await expect(dialog(page)).toContainText("还没下载 DINOv2（84.2 MB）");
    await dialog(page).getByRole("button", { name: "现在下载" }).click();
    await expect(bar(page)).toContainText("下载权重 dinov2-reg-small");
    await bar(page).getByRole("button", { name: "知道了" }).click();

    station.setTrainingScript([
        { say: { type: "history", step: 10, loss: 0.98 } },
        { say: { type: "history", step: 20, loss: 0.4 } },
        { say: { type: "progress", stage: "train", fraction: 0.1, remaining_sec: 600 } },
        { wait: "never" },
    ]);
    await page.getByRole("button", { name: "开始训练" }).click();
    await dataset(page).selectOption("外观");
    await dialog(page).getByLabel("步数").fill("200");
    await dialog(page).getByText("更多参数").click();
    await dialog(page).getByLabel("输入边长").fill("300");
    await dialog(page).getByRole("button", { name: "开始训练" }).click();
    await expect(dialog(page).getByRole("alert")).toContainText("14 的倍数");
    await dialog(page).getByLabel("输入边长").fill("280");
    await dialog(page).getByRole("button", { name: "开始训练" }).click();
    await expect(page.getByTestId("train-progress")).toHaveText("正在训练，还要约 10 分钟");
    await expect(detail(page)).toContainText("200 步，批大小 8");
    await expect(page.getByRole("img", { name: "损失（越低越好）：第 20 步 0.4" })).toBeVisible();
    await expect(detail(page).getByRole("button", { name: "提前结束" })).toHaveCount(0);

    // 不能提前结束，只能取消；再来一次，参数还在。
    await bar(page).getByRole("button", { name: "取消" }).click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "取消任务" }).click();
    await expect(page.getByTestId("trainings")).toContainText("取消了");
    const sample = (filename: string, label: string, score: number) => ({ filename, label, score });
    const report = {
        suggested_threshold: 0.352,
        validation_samples: [
            sample("ok-1.png", "good", 0.11),
            sample("ok-2.png", "good", 0.204),
            sample("bad-1.png", "defect", 0.5),
            sample("bad-2.png", "defect", 0.87),
        ],
    };
    const meta = { ...META, task: "anomaly", architecture: "dinomaly-small", classes: [] };
    station.setTrainingScript([
        { write: "model.onnx", text: "onnx" },
        { write: "train_report.json", text: JSON.stringify(report) },
        { write: "model.json", text: JSON.stringify({ ...meta, name: "外观-第1版" }) },
        DONE,
    ]);
    await detail(page).getByRole("button", { name: "改参数再训练" }).click();
    await expect(dialog(page).getByLabel("步数")).toHaveValue("200");
    await dialog(page).getByText("更多参数").click();
    await expect(dialog(page).getByLabel("输入边长")).toHaveValue("280");
    await dialog(page).getByRole("button", { name: "开始训练" }).click();
    await detail(page).getByRole("button", { name: "看模型" }).click();
    await expect(page.getByTestId("anomaly-result")).toHaveText(
        "良品和缺陷能分开：2 张良品最高 0.204，2 张缺陷最低 0.500。" +
            "阈值用建议的 0.352，验证图上不漏检也不误报。",
    );
    const model = page.getByRole("complementary", { name: "模型详情" });
    await model.getByText("验证图的分数（4 张").click();
    await expect(model).toContainText("bad-2.png缺陷 0.870");
});

test("良品比对：没有步数，不带 max_steps，训练详情和模型结果对", async ({ page }, testInfo) => {
    await page.setViewportSize({ width: 1366, height: 900 });
    await station.addDataset("外壳", { images: 20, good_images: 16, defect_images: 4 }, token);
    station.setTrainingScript([{ write: "dinov2-reg-small.safetensors", text: "weights" }, DONE]);
    await openTraining(page);
    await page.getByRole("button", { name: "开始训练" }).click();
    await dataset(page).selectOption("外壳");
    await dialog(page).getByLabel("步数").fill("0");
    await dialog(page).getByLabel("尺寸").selectOption("patchcore-small");
    await expect(dialog(page).getByLabel("步数")).toHaveCount(0);
    await expect(dialog(page)).toContainText("少一个孔");
    await dialog(page).getByText("更多参数").click();
    await expect(dialog(page).getByLabel("留出多少")).toHaveCount(0);
    await expect(dialog(page)).toContainText("还没下载 DINOv2（84.2 MB）");
    await page.screenshot({ path: testInfo.outputPath("patchcore-1-dialog.png") });
    await dialog(page).getByRole("button", { name: "现在下载" }).click();
    await expect(bar(page)).toContainText("下载权重 dinov2-reg-small");
    await bar(page).getByRole("button", { name: "知道了" }).click();

    // 先填错 Dinomaly 的步数再换成良品比对，能开始；options 里没有 max_steps / val_ratio。
    station.setTrainingScript([
        { say: { type: "progress", stage: "train", fraction: 0.3, remaining_sec: 120 } },
        { wait: "never" },
    ]);
    await page.getByRole("button", { name: "开始训练" }).click();
    await dataset(page).selectOption("外壳");
    await dialog(page).getByLabel("步数").fill("0");
    await dialog(page).getByLabel("尺寸").selectOption("patchcore-small");
    await dialog(page).getByText("更多参数").click();
    await dialog(page).getByLabel("批大小").fill("4");
    await dialog(page).getByRole("button", { name: "开始训练" }).click();
    await expect(page.getByTestId("train-progress")).toHaveText("正在记良品的特征，还要约 2 分钟");
    await expect(page.getByTestId("trainings")).toContainText("良品比对 small");
    await expect(detail(page)).toContainText("缺陷检测，良品比对 small");
    await expect(detail(page)).toContainText("输入 392 × 392，批大小 4");
    await expect(detail(page).locator(".training-curve")).toHaveCount(0);
    await page.screenshot({ path: testInfo.outputPath("patchcore-2-detail.png") });

    const jobsRes = await page.request.get(`${station.url()}api/v1/training/jobs`, {
        headers: { Authorization: `Bearer ${token}` },
    });
    expect(jobsRes.ok()).toBe(true);
    const started = (await jobsRes.json()).jobs.find((j: { kind: string }) => j.kind === "train");
    expect(started.request.variant).toBe("patchcore-small");
    expect(started.request.options).toEqual({
        size: 392,
        batch_size: 4,
        seed: 0,
        device: "auto",
    });

    await bar(page).getByRole("button", { name: "取消" }).click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "取消任务" }).click();

    // 做完后看模型库结果：标题、无缺陷图和分不开的文案都不提验证图和步数。
    const sample = (filename: string, label: string, score: number) => ({ filename, label, score });
    const meta = {
        ...META,
        task: "anomaly",
        architecture: "patchcore-small",
        input_width: 392,
        input_height: 392,
        classes: [],
    };
    const overlapReport = {
        suggested_threshold: null,
        validation_samples: [
            sample("ok-1.png", "good", 0.42),
            sample("ok-2.png", "good", 0.55),
            sample("bad-1.png", "defect", 0.48),
        ],
    };
    station.setTrainingScript([
        { write: "model.onnx", text: "onnx" },
        { write: "train_report.json", text: JSON.stringify(overlapReport) },
        { write: "model.json", text: JSON.stringify({ ...meta, name: "外壳-第1版" }) },
        DONE,
    ]);
    await detail(page).getByRole("button", { name: "改参数再训练" }).click();
    await expect(dialog(page).getByLabel("尺寸")).toHaveValue("patchcore-small");
    await expect(dialog(page).getByLabel("步数")).toHaveCount(0);
    await dialog(page).getByRole("button", { name: "开始训练" }).click();
    await detail(page).getByRole("button", { name: "看模型" }).click();
    const model = page.getByRole("complementary", { name: "模型详情" });
    await expect(model.getByRole("heading", { name: "训练后的结果" })).toBeVisible();
    await expect(page.getByTestId("anomaly-result")).toHaveText(
        "良品和缺陷分不开：2 张良品最高 0.550，1 张缺陷最低 0.480。" +
            "阈值用 0.5 时漏检 1 张、误报 1 张。可以多放些良品图、把输入边长改大，或者改用 Dinomaly 再试。",
    );
    await model.getByText("每张图的分数（3 张").click();
    await expect(model).toContainText("bad-1.png缺陷 0.480");
    await page.screenshot({ path: testInfo.outputPath("patchcore-3-model.png") });

    // 没有缺陷图时的文案：比良品最高分高两成，不提验证用的良品图。
    const goodOnlyReport = {
        validation_samples: [sample("ok-1.png", "good", 0.31), sample("ok-2.png", "good", 0.417)],
    };
    station.setTrainingScript([
        { write: "model.onnx", text: "onnx" },
        { write: "train_report.json", text: JSON.stringify(goodOnlyReport) },
        { write: "model.json", text: JSON.stringify({ ...meta, name: "外壳-第2版" }) },
        DONE,
    ]);
    await page.getByRole("tab", { name: "训练", exact: true }).click();
    await detail(page).getByRole("button", { name: "改参数再训练" }).click();
    await dialog(page).getByRole("button", { name: "开始训练" }).click();
    await detail(page).getByRole("button", { name: "看模型" }).click();
    await expect(page.getByTestId("anomaly-result")).toHaveText(
        "数据集里没有缺陷图，不知道能不能把缺陷挑出来。" +
            "阈值 0.5 比 2 张良品里分数最高的一张高两成。放几张缺陷图再训练，才有建议阈值。",
    );
});

test("D-FINE：尺寸分组、下载对应 COCO 权重、列表和详情名字、接着训练只列同结构", async ({
    page,
}) => {
    const violations = watchPolicyViolations(page);
    await station.addDataset("零件C", BOXES, token);
    await openTraining(page);

    // 默认还是 RF-DETR nano；检测的尺寸分两组；切到 D-FINE nano 提示下载对应权重。
    await page.getByRole("button", { name: "开始训练" }).click();
    await dataset(page).selectOption("零件C");
    const sizeSelect = dialog(page).getByLabel("尺寸");
    await expect(sizeSelect).toHaveValue("nano");
    await expect(sizeSelect.locator("optgroup")).toHaveCount(2);
    await expect(sizeSelect.locator('optgroup[label="RF-DETR"] option')).toHaveCount(4);
    await expect(
        sizeSelect.locator('optgroup[label="D-FINE（快，适合没有显卡的工控机）"] option'),
    ).toHaveCount(2);
    await sizeSelect.selectOption("d-fine-nano");
    await expect(dialog(page).getByLabel("从哪开始").locator('option[value=""]')).toHaveText(
        "COCO 权重（第一次训练选它）",
    );
    await expect(dialog(page)).toContainText("还没下载 D-FINE 的权重（14.6 MB）");
    await expect(dialog(page).getByRole("button", { name: "开始训练" })).toBeDisabled();

    station.setTrainingScript([{ write: "d-fine-nano-coco.safetensors", text: "weights" }, DONE]);
    await dialog(page).getByRole("button", { name: "现在下载" }).click();
    await expect(dialog(page)).toBeHidden();
    await expect(bar(page)).toContainText("下载权重 d-fine-nano-coco");
    await bar(page).getByRole("button", { name: "知道了" }).click();

    // 开始训练 D-FINE nano：请求带 d-fine-nano-coco，列表和详情显示 D-FINE nano 和 COCO 权重。
    const dfineMeta = {
        ...META,
        name: "零件C-第1版",
        architecture: "d-fine-nano",
        input_width: 640,
        input_height: 640,
        mean: [0, 0, 0],
        std: [1, 1, 1],
    };
    station.setTrainingScript([
        { say: { type: "progress", stage: "train", fraction: 0.2, epoch: 1, epochs: 10 } },
        ...OUTPUTS,
        { write: "model.json", text: JSON.stringify(dfineMeta) },
        DONE,
    ]);
    await page.getByRole("button", { name: "开始训练" }).click();
    await dataset(page).selectOption("零件C");
    await sizeSelect.selectOption("d-fine-nano");
    await dialog(page).getByLabel("轮数").fill("10");
    await dialog(page).getByRole("button", { name: "开始训练" }).click();
    await expect(page.getByTestId("trainings")).toContainText("D-FINE nano");
    await expect(page.getByTestId("trainings")).toContainText("做完了");
    await expect(detail(page)).toContainText("检测，D-FINE nano");
    await expect(detail(page)).toContainText("从哪开始COCO 权重");

    const jobsRes = await page.request.get(`${station.url()}api/v1/training/jobs`, {
        headers: { Authorization: `Bearer ${token}` },
    });
    expect(jobsRes.ok()).toBe(true);
    const started = (await jobsRes.json()).jobs.find((j: { kind: string }) => j.kind === "train");
    expect(started.request.variant).toBe("d-fine-nano");
    expect(started.request.init).toEqual({ weights: "d-fine-nano-coco" });

    // 接着训练只列同结构同尺寸：RF-DETR nano 和 D-FINE small 都看不到零件C-第1版，D-FINE nano 看得到。
    await page.getByRole("button", { name: "开始训练" }).click();
    await dataset(page).selectOption("零件C");
    const initSelect = dialog(page).getByLabel("从哪开始");
    await expect(initSelect.locator('option[value="零件C-第1版"]')).toHaveCount(0);
    await sizeSelect.selectOption("d-fine-nano");
    await expect(initSelect.locator('option[value="零件C-第1版"]')).toHaveCount(1);
    await sizeSelect.selectOption("d-fine-small");
    await expect(initSelect.locator('option[value="零件C-第1版"]')).toHaveCount(0);
    await expect(dialog(page)).toContainText("还没下载 D-FINE 的权重（39.6 MB）");
    await dialog(page).getByRole("button", { name: "取消" }).click();
    expect(violations).toEqual([]);
});
