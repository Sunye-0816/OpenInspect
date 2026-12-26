// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页上训练的部分：没装训练环境的电脑上只有一句话；任务的进度、日志、取消和结果；权重的下载、
// 导入、删除。用真服务，训练程序是假的（oi_fake_child），不联网。

import { existsSync, mkdirSync, readFileSync, writeFileSync } from "node:fs";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import { watchPolicyViolations } from "./pages";
import { TestStation } from "./station";

async function openModels(page: Page, url: string, token?: string) {
    if (token !== undefined) {
        await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
    }
    await page.goto(url);
    await page.getByRole("button", { name: "模型", exact: true }).click();
}

const bar = (page: Page) => page.getByTestId("training-bar");
const row = (page: Page, name: string) =>
    page.getByTestId("weights").getByRole("row").filter({ hasText: name });

let station: TestStation;

test.beforeEach(async () => {
    station = await TestStation.start();
});

test.afterEach(async () => {
    await station.dispose();
});

test("没装训练环境：工程师看到一句说明，操作工什么也不多", async ({ page, browser }) => {
    await openModels(page, station.url(), await station.login());
    await expect(page.getByTestId("training-note")).toHaveText(
        "训练和转换请到装了训练环境的电脑上做。",
    );
    await expect(page.getByRole("tab")).toHaveText(["模型库", "字模库"]);
    const viewer = await browser.newPage();
    await openModels(viewer, station.url());
    await expect(viewer.getByTestId("no-models")).toBeVisible();
    await expect(viewer.getByTestId("training-note")).toBeHidden();
    await viewer.close();
});

test("任务的进度条：看进度和日志，取消；没做成的说明原因，刷新页面还看得到", async ({
    page,
    browser,
}) => {
    const violations = watchPolicyViolations(page);
    await station.installTraining();
    const token = await station.login();
    await openModels(page, station.url(), token);
    await expect(page.getByTestId("no-models")).toBeVisible();
    await expect(page.getByTestId("training-note")).toBeHidden();
    const viewer = await browser.newPage();
    await openModels(viewer, station.url());

    station.setTrainingScript([
        { log: "GET https://example.invalid/model.safetensors\n" },
        {
            say: {
                type: "progress",
                stage: "download",
                fraction: 0.25,
                done_bytes: 30 * 1024 * 1024,
                total_bytes: 120 * 1024 * 1024,
                remaining_sec: 185,
            },
        },
        { wait: "never" },
    ]);
    const start = () => station.startJob({ kind: "fetch_weights", weights: "dinov2-small" }, token);
    await start();
    const progress = "正在下载，30.0 MB / 120.0 MB，还要约 3 分钟";
    await expect(bar(page)).toContainText("下载权重 dinov2-small");
    await expect(bar(page)).toContainText(progress);
    // 操作工也看得到进度，但不能取消、看日志。
    await expect(bar(viewer)).toContainText(progress);
    await expect(bar(viewer).getByRole("button")).toHaveCount(0);
    await bar(page).getByRole("button", { name: "看日志" }).click();
    await expect(page.getByTestId("job-log")).toContainText("GET https://example.invalid");
    await page.getByRole("button", { name: "关闭" }).click();
    await bar(page).getByRole("button", { name: "取消任务" }).click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "取消任务" }).click();
    await expect(bar(page)).toBeHidden();
    await expect(bar(viewer)).toBeHidden();

    station.setTrainingScript([
        {
            say: {
                type: "error",
                code: "Internal",
                reason: "download_failed",
                message: "no route",
            },
        },
        { exit: 1 },
    ]);
    await start();
    await expect(bar(page)).toContainText("下载不了");
    await page.reload();
    await page.getByRole("button", { name: "模型", exact: true }).click();
    await expect(bar(page)).toContainText("下载不了");
    await bar(page).getByRole("button", { name: "知道了" }).click();
    await expect(bar(page)).toBeHidden();
    // 刷新以后也不再出现。
    await page.reload();
    await page.getByRole("button", { name: "模型", exact: true }).click();
    await expect(page.getByTestId("no-models")).toBeVisible();
    await expect(bar(page)).toBeHidden();
    expect(violations).toEqual([]);
    await viewer.close();
});

test("下载权重：先确认只能测试，下好了能删；有任务在跑时不能再开始", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    await station.installTraining();
    await openModels(page, station.url(), await station.login());
    await page.getByRole("tab", { name: "权重和转换" }).click();
    await expect(page.getByTestId("weights").locator("tbody tr")).toHaveCount(19);
    const nano = row(page, "rf-detr-nano-coco");
    const dinov2 = row(page, "dinov2-small");
    await expect(nano).toContainText("仅测试");
    await expect(dinov2).toContainText("训练出的模型可以交付");
    await expect(dinov2).not.toContainText("仅测试");

    station.setTrainingScript([{ wait: "never" }]);
    await nano.getByRole("button", { name: "下载" }).click();
    const dialog = page.getByRole("dialog", { name: "下载 rf-detr-nano-coco" });
    const submit = dialog.getByRole("button", { name: "下载" });
    await expect(submit).toBeDisabled();
    await dialog.getByLabel("我知道它不能交付给客户").check();
    await submit.click();
    await expect(dialog).toBeHidden();
    await expect(bar(page)).toContainText("下载权重 rf-detr-nano-coco");
    await expect(dinov2.getByRole("button", { name: "下载" })).toBeDisabled();
    await bar(page).getByRole("button", { name: "取消任务" }).click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "取消任务" }).click();
    await expect(dinov2.getByRole("button", { name: "下载" })).toBeEnabled();
    await expect(nano.getByRole("button", { name: "下载" })).toBeEnabled();

    station.setTrainingScript([
        { write: "rf-detr-nano.pth", text: "weights" },
        { say: { type: "result", result: {} } },
    ]);
    await nano.getByRole("button", { name: "下载" }).click();
    await dialog.getByLabel("我知道它不能交付给客户").check();
    await submit.click();
    await expect(bar(page)).toContainText("做完了");
    await expect(nano).toContainText("已下好");
    const file = path.join(station.trainingDir, "weights", "rf-detr-nano.pth");
    expect(existsSync(file)).toBe(true);
    await nano.getByRole("button", { name: "删除" }).click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "删除" }).click();
    await expect(nano.getByRole("button", { name: "下载" })).toBeVisible();
    expect(existsSync(file)).toBe(false);
    expect(violations).toEqual([]);
});

test("从文件导入权重：文件交给任务；校验值不对时说明原因", async ({ page }) => {
    await station.installTraining();
    await openModels(page, station.url(), await station.login());
    await page.getByRole("tab", { name: "权重和转换" }).click();
    station.setTrainingScript([
        { say: { type: "error", code: "Internal", reason: "checksum_mismatch", message: "bad" } },
        { exit: 1 },
    ]);
    await row(page, "dinov2-small").getByRole("button", { name: "从文件导入" }).click();
    const dialog = page.getByRole("dialog", { name: "从文件导入 dinov2-small" });
    const submit = dialog.getByRole("button", { name: "导入" });
    await expect(submit).toBeDisabled();
    await dialog.getByLabel("权重文件").setInputFiles({
        name: "model.safetensors",
        mimeType: "application/octet-stream",
        buffer: Buffer.alloc(200_000, 7),
    });
    const started = page.waitForRequest(
        (r) => r.method() === "POST" && r.url().endsWith("/training/jobs"),
    );
    await submit.click();
    expect((await started).postDataJSON()).toMatchObject({
        kind: "fetch_weights",
        weights: "dinov2-small",
        upload: expect.any(String) as unknown,
        accept_evaluation_only: false,
    });
    await expect(dialog).toBeHidden();
    await expect(bar(page)).toContainText("导入权重 dinov2-small");
    await expect(bar(page)).toContainText("文件的校验值不对");
});

test("SAM 3 只能从文件导入，要先同意许可证", async ({ page }) => {
    await station.installTraining();
    await openModels(page, station.url(), await station.login());
    await page.getByRole("tab", { name: "权重和转换" }).click();
    await expect(row(page, "sam2.1-tiny").getByRole("button", { name: "下载" })).toBeEnabled();
    const sam3 = row(page, "sam3");
    await expect(sam3).toContainText("标注助手");
    await expect(sam3.getByRole("button", { name: "下载" })).toHaveCount(0);
    station.setTrainingScript([
        { write: "sam3.safetensors", text: "weights" },
        { say: { type: "result", result: {} } },
    ]);
    await sam3.getByRole("button", { name: "从文件导入" }).click();
    const dialog = page.getByRole("dialog", { name: "从文件导入 sam3" });
    await expect(dialog.getByRole("link", { name: "它的许可证" })).toHaveAttribute(
        "href",
        /^https:\/\/github\.com\/facebookresearch\/sam3\//,
    );
    const submit = dialog.getByRole("button", { name: "导入" });
    await dialog.getByLabel("权重文件").setInputFiles({
        name: "model.safetensors",
        mimeType: "application/octet-stream",
        buffer: Buffer.alloc(1000, 7),
    });
    await expect(submit).toBeDisabled();
    await dialog.getByLabel("我看过并同意它的许可证").check();
    const started = page.waitForRequest(
        (r) => r.method() === "POST" && r.url().endsWith("/training/jobs"),
    );
    await submit.click();
    expect((await started).postDataJSON()).toMatchObject({
        weights: "sam3",
        accept_evaluation_only: false,
        accept_license: true,
    });
    await expect(sam3).toContainText("已下好");
    await expect(sam3.getByRole("button", { name: "转换" })).toHaveCount(0);
});

test("转换官方权重：做完进模型库，标着仅测试；点“看模型”打开它", async ({ page }) => {
    await station.installTraining();
    const weights = path.join(station.trainingDir, "weights");
    mkdirSync(weights);
    writeFileSync(path.join(weights, "rf-detr-nano.pth"), "weights");
    const meta = {
        schema_version: 2,
        name: "rf-detr-nano-coco",
        task: "detect",
        architecture: "rf-detr-nano",
        license: "Apache-2.0",
        source: "https://github.com/roboflow/rf-detr",
        evaluation_only: true,
        input_width: 384,
        input_height: 384,
        input_channels: 3,
        color: "rgb",
        resize: "stretch",
        mean: [0.485, 0.456, 0.406],
        std: [0.229, 0.224, 0.225],
        classes: ["", "person"],
    };
    station.setTrainingScript([
        { say: { type: "progress", stage: "export", fraction: 0.5 } },
        { write: "model.onnx", text: "onnx" },
        { write: "model.json", text: JSON.stringify(meta) },
        { say: { type: "result", result: {} } },
    ]);
    await openModels(page, station.url(), await station.login());
    await page.getByRole("tab", { name: "权重和转换" }).click();
    await row(page, "rf-detr-nano-coco").getByRole("button", { name: "转换" }).click();
    const dialog = page.getByRole("dialog", { name: "转换 rf-detr-nano-coco" });
    const submit = dialog.getByRole("button", { name: "开始转换" });
    await expect(submit).toBeDisabled();
    await dialog.getByLabel("我知道它不能交付给客户").check();
    await dialog.getByLabel("模型的名字").fill("nano-官方");
    await submit.click();
    await expect(dialog).toBeHidden();
    await expect(bar(page)).toContainText("转换出模型“nano-官方”做完了");
    await bar(page).getByRole("button", { name: "看模型" }).click();
    await expect(page.getByTestId("model-detail")).toContainText("nano-官方");
    await expect(page.getByTestId("model-detail")).toContainText("只能用来开发测试");
});

test("转换自己的 .pth：许可证和来源必填，名字重了改名不重传", async ({ page }) => {
    await station.installTraining();
    const taken = path.join(station.dir, "models", "零件B");
    mkdirSync(taken, { recursive: true });
    writeFileSync(path.join(taken, "model.json"), "{}");
    station.setTrainingScript([{ wait: "never" }]);
    await openModels(page, station.url(), await station.login());
    let uploads = 0;
    page.on("request", (r) => {
        if (r.method() === "POST" && new URL(r.url()).pathname === "/api/v1/uploads") uploads++;
    });
    await page.getByRole("tab", { name: "权重和转换" }).click();
    await page.getByRole("button", { name: "转换自己的 .pth" }).click();
    const dialog = page.getByRole("dialog", { name: "转换自己的 .pth" });
    const submit = dialog.getByRole("button", { name: "开始转换" });
    await submit.click();
    await expect(dialog.getByRole("alert")).toHaveText("还没选 .pth 文件");
    await dialog.getByLabel("检查点文件").setInputFiles({
        name: "checkpoint_best_total.pth",
        mimeType: "application/octet-stream",
        buffer: Buffer.alloc(300_000, 7),
    });
    await dialog.getByLabel("训练时用的尺寸").selectOption("seg-nano");
    await expect(
        dialog.getByLabel("训练时用的尺寸").locator('option[value^="d-fine-"]'),
    ).toHaveCount(0);
    await submit.click();
    await expect(dialog.getByRole("alert")).toHaveText("还没填许可证");
    await dialog.getByLabel("许可证").fill("Apache-2.0");
    await submit.click();
    await expect(dialog.getByRole("alert")).toHaveText("还没填来源");
    await dialog.getByLabel("来源").fill("2026-11 在旧电脑上训练");
    await dialog.getByLabel("模型的名字").fill("零件B");
    await submit.click();
    await expect(dialog.getByRole("alert")).toHaveText("已经有同名的模型，请换个名字");
    await dialog.getByLabel("模型的名字").fill("零件B-第2版");
    await submit.click();
    await expect(dialog).toBeHidden();
    await expect(bar(page)).toContainText("转换出模型“零件B-第2版”");
    expect(uploads).toBe(1);
    const job = JSON.parse(
        readFileSync(path.join(station.trainingDir, "jobs", "1", "worker.json"), "utf8"),
    ) as Record<string, unknown>;
    expect(job).toMatchObject({
        kind: "convert",
        name: "零件B-第2版",
        variant: "seg-nano",
        license: "Apache-2.0",
        source: "2026-11 在旧电脑上训练",
        accept_evaluation_only: false,
    });
});
