// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// HTTP 回复可能迟于下一次状态推送，不能让已停下的工位又变成“正在停止”。

import { expect, test } from "@playwright/test";
import { FakeStation } from "./fakeStation";

let fake: FakeStation;

test.beforeEach(async ({ page }) => {
    fake = await FakeStation.start(["top"]);
    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await expect(page.getByRole("button", { name: "停止运行" })).toBeEnabled();
});

test.afterEach(async () => {
    await fake?.dispose();
});

test("停止完成后才收到停止中的旧快照，仍能开始运行、保存和试跑", async ({ page }) => {
    fake.registry.operators.push({
        name: "judge.constant",
        label: "固定判定",
        summary: "",
        version: "1.0.0",
        license: "Apache-2.0",
        side_effects: false,
        inputs: [],
        outputs: [{ name: "ok", type: "bool", label: "合格" }],
        params: [],
    });
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await page.getByTestId("flow-edit").click();
    await page.locator('[data-op="judge.constant"]').click();
    await page.getByTestId("flow-try-toggle").click();
    await page.getByTestId("try-file").setInputFiles({
        name: "sample.pgm",
        mimeType: "image/x-portable-graymap",
        buffer: Buffer.from("P2\n1 1\n255\n42\n"),
    });
    await expect(page.getByTestId("try-choices")).toContainText("sample.pgm");
    const save = page.getByTestId("flow-save");
    const tryRun = page.getByTestId("try-run");
    await expect(save).toBeDisabled();
    await expect(tryRun).toBeDisabled();

    // 扣住第一份 GET /run 回复，让下一份先到。
    const url = "**/api/v1/run";
    let release!: () => void;
    const hold = new Promise<void>((resolve) => (release = resolve));
    await page.route(
        url,
        async (route) => {
            const response = await route.fetch();
            await hold;
            await route.fulfill({ response });
        },
        { times: 1 },
    );
    fake.setRunState("stopping");
    await expect.poll(() => fake.runReads).toBe(1);
    const latest = page.waitForResponse(url);
    fake.setRunState("stopped");
    await (await latest).finished();
    await expect(save).toBeEnabled();
    await expect(tryRun).toBeEnabled();

    const old = page.waitForResponse(url);
    release();
    await (await old).finished();
    // 回复读完以后让 React 有机会把错误的状态画出来。
    await page.evaluate(
        () =>
            new Promise<void>((resolve) =>
                requestAnimationFrame(() => requestAnimationFrame(() => resolve())),
            ),
    );
    await expect(page.getByRole("button", { name: "开始运行" })).toBeEnabled();
    await expect(save).toBeEnabled();
    await expect(tryRun).toBeEnabled();
});

test("本机停止请求的回复晚于另一台电脑再次启动，仍能停止新的运行", async ({ page }) => {
    let release!: () => void;
    const hold = new Promise<void>((resolve) => (release = resolve));
    await page.route("**/api/v1/run/stop", async (route) => {
        fake.setRunState("stopped");
        const stopped = fake.run;
        await hold;
        await route.fulfill({ json: stopped });
    });
    const first = page.waitForResponse("**/api/v1/run");
    await page.getByRole("button", { name: "停止运行" }).click();
    await (await first).finished();
    const next = page.waitForResponse("**/api/v1/run");
    fake.setRunState("running");
    await (await next).finished();
    release();
    await expect(page.getByRole("button", { name: "停止运行" })).toBeEnabled();
});
