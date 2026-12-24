// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 在界面里装训练环境：管理员先看检查结果，再开始装，装好以后出现训练的几页；也能删掉。用真服务，uv 和训练程序
// 是假的。检查要连外面的网站，结果由测试给。

import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import type { TrainingSetupCheck } from "../../src/api/types";
import { watchPolicyViolations } from "./pages";
import { ADMIN, TestStation } from "./station";

const GIB = 1024 ** 3;
const CHECK: TrainingSetupCheck = {
    gpus: [{ name: "NVIDIA GeForce RTX 4070", driver: "591.44", usable: true, problem: null }],
    device: "cuda",
    free_bytes: 476 * GIB,
    needed_bytes: 12 * GIB,
    network: "ok",
    network_error: null,
};

let station: TestStation;

test.beforeEach(async () => {
    station = await TestStation.start();
    await station.addTrainingTools();
});

test.afterEach(async () => {
    await station.dispose();
});

async function openModels(page: Page, token: string) {
    await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
    await page.goto(station.url());
    await page.getByRole("button", { name: "模型", exact: true }).click();
}

// 只检查的请求由测试回答，别的照样给服务。asked 里是问过的选项。
async function answerChecks(page: Page, answer: () => TrainingSetupCheck) {
    const asked: Record<string, unknown>[] = [];
    await page.route("**/api/v1/training/env", async (route) => {
        const body = route.request().postDataJSON() as Record<string, unknown> | null;
        if (body?.check_only !== true) return route.fallback();
        asked.push(body);
        await route.fulfill({ json: { check: answer() } });
    });
    return asked;
}

test("管理员检查、安装、看结果、删除", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    let check: TrainingSetupCheck = {
        ...CHECK,
        gpus: [{ ...CHECK.gpus[0]!, driver: "531.14", usable: false, problem: "driver_too_old" }],
        device: "cpu",
        network: "failed",
    };
    const asked = await answerChecks(page, () => check);
    await openModels(page, await station.login(ADMIN));
    await expect(page.getByRole("tab")).toHaveText(["模型库", "字模库"]);
    await page.getByRole("button", { name: "安装训练环境" }).click();
    const dialog = page.getByRole("dialog", { name: "安装训练环境" });
    const notes = dialog.getByTestId("setup-check");
    await expect(notes).toContainText("RTX 4070 的驱动 531.14 太旧，要 580 以上");
    await expect(notes).toContainText("只能用处理器训练");
    await expect(notes).toContainText("下载的网站连不上");
    await expect(dialog.getByLabel("从哪下载")).toHaveValue("china");
    await expect(dialog.getByLabel(/^装在哪/)).toHaveValue(station.trainingDir);

    // 换了选项要重新查才能装。
    check = CHECK;
    await dialog.getByLabel("从哪下载").selectOption("official");
    await dialog.getByLabel(/^代理/).fill("http://10.0.0.1:7890");
    await expect(notes).toBeHidden();
    await dialog.getByRole("button", { name: "检查", exact: true }).click();
    await expect(notes).toContainText("用显卡训练：NVIDIA GeForce RTX 4070（驱动 591.44）");
    await expect(notes).toContainText("大约要占 12.00 GB，这个盘还剩 476.00 GB");
    expect(asked.map((a) => [a.source, a.proxy])).toEqual([
        ["china", null],
        ["official", "http://10.0.0.1:7890"],
    ]);

    station.setTrainingScript([
        {
            say: {
                type: "progress",
                stage: "download",
                done_bytes: GIB,
                total_bytes: 3 * GIB,
                fraction: 0.3,
                remaining_sec: 240,
            },
        },
        { wait: "stop" },
    ]);
    await dialog.getByRole("button", { name: "开始安装" }).click();
    await expect(dialog).toBeHidden();
    const bar = page.getByTestId("training-bar");
    await expect(bar).toContainText("安装训练环境");
    await expect(bar).toContainText("正在下载，1.00 GB / 3.00 GB，还要约 4 分钟");
    await expect(page.getByTestId("training-note")).toBeHidden();
    await bar.getByRole("button", { name: "取消任务" }).click();
    const confirm = page.getByTestId("confirm-dialog");
    await expect(confirm).toContainText("已经下载好的留着");
    await confirm.getByRole("button", { name: "取消任务" }).click();
    await expect(bar).toBeHidden();

    // 再装一次，这次装好了。
    station.setTrainingScript([
        {
            say: {
                type: "result",
                result: {
                    python: path.join(station.dir, "station.json"), // 只看在不在
                    packages: "p1",
                    versions: { python: "3.12.16", torch: "2.16.0+cu132" },
                    devices: [
                        { id: "cuda", name: "NVIDIA GeForce RTX 4070", memory_bytes: 12 * GIB },
                    ],
                    gpu_error: null,
                },
            },
        },
    ]);
    await page.getByRole("button", { name: "安装训练环境" }).click();
    await expect(notes).toBeVisible();
    await dialog.getByRole("button", { name: "开始安装" }).click();
    await expect(bar).toContainText("做完了");
    await expect(page.getByRole("tab")).toHaveText([
        "模型库",
        "字模库",
        "数据集",
        "训练",
        "权重和转换",
        "训练环境",
    ]);
    await page.getByRole("tab", { name: "训练环境" }).click();
    await expect(page.getByTestId("training-device")).toHaveText(
        "NVIDIA GeForce RTX 4070，显存 12.00 GB",
    );
    await expect(page.getByText("2.16.0+cu132")).toBeVisible();

    await page.getByRole("button", { name: "删除训练环境" }).click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "删除" }).click();
    await expect(page.getByTestId("training-note")).toContainText("还没装训练环境");
    await expect(page.getByRole("tab")).toHaveText(["模型库", "字模库"]);
    expect(violations).toEqual([]);
});

test("工程师看到要找管理员；磁盘不够时不能开始", async ({ page, browser }) => {
    await openModels(page, await station.login());
    await expect(page.getByTestId("training-note")).toContainText(
        "请管理员登录后在这里安装训练环境。",
    );
    await expect(page.getByRole("button", { name: "安装训练环境" })).toHaveCount(0);

    const admin = await browser.newPage();
    await answerChecks(admin, () => ({ ...CHECK, gpus: [], device: "cpu", free_bytes: GIB }));
    await openModels(admin, await station.login(ADMIN));
    await admin.getByRole("button", { name: "安装训练环境" }).click();
    const notes = admin.getByTestId("setup-check");
    await expect(notes).toContainText("没有找到 NVIDIA 显卡");
    await expect(notes).toContainText("还剩 1.00 GB，不够");
    await expect(admin.getByRole("button", { name: "开始安装" })).toBeDisabled();
    await admin.close();
});
