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

test("13：未收到 welcome 或断线重连期间不知道运行状态时，保存和试跑置灰并提示正在连接检测服务，零请求", async ({
    page,
}) => {
    // 用一个新的独立 FakeStation，延后首次 welcome（服务本身处于 running）。
    const delayed = await FakeStation.start(["top"]);
    try {
        delayed.tokens.set("tok-eng", { user: "eng", role: "engineer" });
        delayed.registry.operators.push({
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
        delayed.frames.set("top", [
            {
                info: {
                    seq: 1,
                    frame_id: 1,
                    time: "2026-12-11T09:00:01.000+08:00",
                    width: 64,
                    height: 64,
                    channels: 1,
                    depth: "u8",
                },
                image: {
                    width: 64,
                    height: 64,
                    channels: 1,
                    render: (w, h) => new Uint8Array(w * h),
                },
            },
        ]);
        await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
        await page.goto(delayed.url());

        // 不调用 delayed.accept()（延后 welcome）：HTTP 正常，能进入流程页并做本地编辑，但保存和试跑都灰。
        await page.getByRole("button", { name: "流程", exact: true }).click();
        await page.getByTestId("flow-edit").click();
        await page.locator('[data-op="judge.constant"]').click();
        await page.getByTestId("flow-try-toggle").click();
        await expect(page.getByTestId("try-choices")).toContainText("第 1 件");

        const save = page.getByTestId("flow-save");
        const tryRun = page.getByTestId("try-run");
        const note = page.getByTestId("flow-run-note");
        await expect(save).toBeDisabled();
        await expect(tryRun).toBeDisabled();
        const connecting = "正在连接检测服务，连上以后才能保存、试跑，可以先改着。";
        await expect(note).toHaveText(connecting);
        await expect(save).toHaveAttribute("title", connecting);
        await expect(tryRun).toHaveAttribute("title", connecting);

        // 快捷键保存与自动试跑都零请求。
        await page.keyboard.press("Control+s");
        await page.getByTestId("try-auto").check();
        await page.waitForTimeout(700);
        expect(delayed.flowSaves).toHaveLength(0);
        expect(delayed.tryRequests).toHaveLength(0);

        // 收到首次 welcome（running）：切换到运行中提示，依然零请求。
        const { socket: s1 } = await delayed.accept();
        await expect(note).toContainText("正在运行");
        await expect(save).toBeDisabled();
        await expect(tryRun).toBeDisabled();
        expect(delayed.flowSaves).toHaveLength(0);
        expect(delayed.tryRequests).toHaveLength(0);

        // 停止运行后恢复可用。
        await page.getByTestId("try-auto").uncheck();
        delayed.setRunState("stopped");
        await expect(save).toBeEnabled();
        await expect(tryRun).toBeEnabled();

        // 断线期间服务又开始运行，在重连 welcome 到来前保持禁用且零请求。
        delayed.run = { ...delayed.run, state: "running" };
        s1.close(1001);
        await expect(page.getByTestId("disconnected")).toBeVisible();
        await expect(save).toBeDisabled();
        await expect(tryRun).toBeDisabled();
        await expect(note).toHaveText(connecting);
        await delayed.accept();
        await expect(page.getByTestId("disconnected")).toHaveCount(0);
        await expect(note).toContainText("正在运行");
        await expect(save).toBeDisabled();
        await expect(tryRun).toBeDisabled();
        expect(delayed.flowSaves).toHaveLength(0);
    } finally {
        await delayed.dispose();
    }
});
