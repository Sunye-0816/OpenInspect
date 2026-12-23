// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页上训练的部分：没装训练环境的电脑上只有一句话；任务的进度、日志、取消和结果；权重的下载、
// 导入、删除。用真服务，训练程序是假的（oi_fake_child），不联网。

import { existsSync } from "node:fs";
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
    await expect(page.getByRole("tab")).toHaveCount(0);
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
    await page.getByRole("tab", { name: "权重" }).click();
    await expect(page.getByTestId("weights").locator("tbody tr")).toHaveCount(11);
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
    await page.getByRole("tab", { name: "权重" }).click();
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
