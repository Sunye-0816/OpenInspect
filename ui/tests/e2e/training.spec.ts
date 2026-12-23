// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页上训练的部分：没装训练环境的电脑上只有一句话；任务的进度、日志、取消和结果。用真服务，训练程序
// 是假的（oi_fake_child），不联网。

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
