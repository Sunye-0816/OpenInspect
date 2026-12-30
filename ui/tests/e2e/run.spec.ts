// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面：两个测试相机工位（灰度的 OK、NG 交替；彩色的流程只认单通道图，每件都出错）。
// 工程师开始和停止；操作工没有按钮；和服务断开时整页提示、画面不清空；别的电脑的预览图降帧。

import { expect, type Locator, test } from "@playwright/test";
import { login, watchPolicyViolations } from "./pages";
import {
    COLOR_STATION,
    ENGINEER,
    GRAY_STATION,
    lanAddress,
    patternStation,
    TestStation,
} from "./station";

let station: TestStation;

test.beforeAll(async () => {
    station = await TestStation.start([GRAY_STATION, COLOR_STATION]);
});

test.afterAll(async () => {
    await station.dispose();
});

// 画布上画出、收到的预览图张数（PreviewStore 写在画布的 data-drawn、data-received 上）。
async function frames(tile: Locator, what: "drawn" | "received"): Promise<number> {
    return Number((await tile.getByTestId("preview").getAttribute(`data-${what}`)) ?? "0");
}

// 同一时刻的判定和第一个测量的判定（一次读出来，中间不会换成下一件）。
function verdicts(tile: Locator): Promise<[string, string]> {
    return tile.evaluate((el) => [
        el.querySelector('[data-testid="verdict"]')?.textContent ?? "",
        el.querySelector('[data-testid="outputs"] .output')?.getAttribute("data-verdict") ?? "",
    ]);
}

async function count(tile: Locator, testId: string): Promise<number> {
    return Number(await tile.getByTestId(testId).textContent());
}

// 画布中间有没有画上东西（四周可能是留白，中间一定是图）。
function canvasHasImage(tile: Locator): Promise<boolean> {
    return tile.getByTestId("preview").evaluate((canvas: HTMLCanvasElement) => {
        const ctx = canvas.getContext("2d");
        if (ctx === null || canvas.width === 0) return false;
        const x = Math.floor(canvas.width / 2);
        const y = Math.floor(canvas.height / 2);
        return (ctx.getImageData(x, y, 1, 1).data[3] ?? 0) > 0;
    });
}

test("工程师开始运行：每格都出图，判定和计数在变；停止以后计数不再变", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    const errors: string[] = [];
    page.on("pageerror", (e) => errors.push(e.message));
    await page.goto(station.url());
    await page.getByRole("button", { name: "登录" }).click();
    await login(page, ENGINEER.name, ENGINEER.password);
    await expect(page.getByTestId("user")).toHaveText(`${ENGINEER.name} · 工程师`);
    await expect(page.getByRole("button", { name: "停止运行" })).toBeDisabled();

    await page.getByRole("button", { name: "开始运行" }).click();
    await expect(page.getByTestId("run-state")).toHaveText("运行中", { timeout: 20_000 });
    await expect(page.getByRole("button", { name: "开始运行" })).toBeDisabled();
    const gray = page.getByTestId("station-gray");
    const color = page.getByTestId("station-color");
    for (const tile of [gray, color]) {
        await expect(tile.getByTestId("camera-state")).toHaveText("运行中");
        await expect.poll(() => frames(tile, "drawn"), { timeout: 10_000 }).toBeGreaterThan(2);
        expect(await canvasHasImage(tile)).toBe(true);
    }

    // 灰度工位每 4 件一个 NG：判定在 OK 和 NG 之间变，NG 时测量值标红。
    const fast = { intervals: [50], timeout: 10_000 };
    await expect.poll(() => verdicts(gray), fast).toEqual(["NG", "fail"]);
    await expect.poll(() => verdicts(gray), fast).toEqual(["OK", "pass"]);
    await expect(gray.getByTestId("outputs")).toContainText("bright_pixels");
    // 彩色工位：每件都是流程出错，写出原因。
    await expect(color.getByTestId("verdict")).toHaveText("出错");
    await expect(color.getByTestId("cycle-error")).toContainText("single-channel U8");

    // 计数跟着每秒的统计在变。
    const total = await count(gray, "total");
    await expect.poll(() => count(gray, "total"), { timeout: 5_000 }).toBeGreaterThan(total);
    await expect.poll(() => count(gray, "fail")).toBeGreaterThan(0);
    await expect.poll(() => count(color, "errors")).toBeGreaterThan(0);
    expect(await count(gray, "pass")).toBeGreaterThan(0);
    await expect(gray.getByTestId("rate")).toHaveText(/^\d+\.\d 件$/);
    await expect(gray.getByTestId("flow-p95")).toHaveText(/^\d+\.\d ms$/);
    await expect(gray.getByTestId("latency-p95")).toHaveText(/^\d+\.\d ms$/);
    await expect(color.getByTestId("latency-p95")).toHaveText("—");
    const latency = gray.getByRole("button", { name: "延迟 p95 说明" });
    await latency.click();
    const note = page.getByRole("dialog", { name: "延迟计时范围" });
    await expect(note).toContainText("最早的图像时间戳");
    await expect(note).toContainText("GenTL");
    await expect(note).toContainText("整帧");
    await expect(note).toContainText("不含此前的传图时间");
    await expect(note).toContainText("出错的件不参与统计");
    await expect(note).toContainText("触发到结果");
    await page.keyboard.press("Escape");
    await expect(note).toBeHidden();

    await page.getByRole("button", { name: "停止运行" }).click();
    await expect(page.getByTestId("run-state")).toHaveText("已停止", { timeout: 20_000 });
    for (const tile of [gray, color]) {
        await expect(tile.getByTestId("camera-state")).toHaveText("已停止");
    }
    const stopped = await gray.getByTestId("total").textContent();
    await page.waitForTimeout(1500);
    await expect(gray.getByTestId("total")).toHaveText(stopped ?? "");
    await expect(gray.getByTestId("rate")).toHaveText("—");
    await expect(gray.getByTestId("latency-p95")).toHaveText(/^\d+\.\d ms$/);
    // 停下以后最后一件的判定和图还在。
    await expect(gray.getByTestId("verdict")).toHaveText(/^(OK|NG)$/);
    expect(await canvasHasImage(gray)).toBe(true);
    await expect(page.getByRole("button", { name: "开始运行" })).toBeEnabled();
    expect(violations).toEqual([]);
    expect(errors).toEqual([]);
});

test("开始失败（设相机参数出错）时显示原因，状态回到已停止", async ({ page }) => {
    const bad = patternStation("bad", 3);
    bad.features.PixelFormat = "Mono12"; // 测试相机不支持
    const broken = await TestStation.start([bad]);
    try {
        await page.goto(broken.url());
        await page.getByRole("button", { name: "登录" }).click();
        await login(page, ENGINEER.name, ENGINEER.password);
        await page.getByRole("button", { name: "开始运行" }).click();
        const error = page.getByTestId("run-error");
        await expect(error).toContainText("开始运行失败");
        await expect(error).toContainText("Mono12");
        await expect(page.getByTestId("run-state")).toHaveText("已停止");
        await expect(page.getByRole("button", { name: "开始运行" })).toBeEnabled();
        // 原因只在运行画面上写一处，不再另外弹提示。
        await expect(page.getByTestId("notice")).toHaveCount(0);
    } finally {
        await broken.dispose();
    }
});

test("操作工没有开始、停止按钮；和服务断开时整页提示，最后的画面不清空", async ({ page }) => {
    await station.control("start", await station.login());
    await page.goto(station.url());
    await expect(page.getByTestId("user")).toHaveText("本机（未登录） · 操作工");
    await expect(page.getByTestId("run-state")).toHaveText("运行中");
    await expect(page.getByRole("button", { name: /开始|停止/ })).toHaveCount(0);
    const gray = page.getByTestId("station-gray");
    await expect.poll(() => frames(gray, "drawn"), { timeout: 10_000 }).toBeGreaterThan(0);
    await expect(gray.getByTestId("verdict")).toHaveText(/^(OK|NG)$/);
    await expect(page.getByTestId("disconnected")).toHaveCount(0);

    await station.stop(); // 服务退出时先停止运行，再断开
    await expect(page.getByTestId("disconnected")).toHaveText("和检测服务断开，正在重连");
    await expect(gray.getByTestId("verdict")).toHaveText(/^(OK|NG)$/);
    expect(await count(gray, "total")).toBeGreaterThan(0);
    expect(await canvasHasImage(gray)).toBe(true);

    await station.launch();
    await expect(page.getByTestId("disconnected")).toHaveCount(0, { timeout: 20_000 });
    await expect(page.getByTestId("connection")).toHaveText("已连接");
    await expect(page.getByTestId("run-state")).toHaveText("已停止");
});

test("别的电脑：预览图每秒最多 4 张（本机是 10 张）", async ({ page }) => {
    const host = lanAddress();
    test.skip(host === null, "这台机器没有局域网地址");
    const token = await station.login();
    await station.control("start", token);
    try {
        await page.goto(station.url(host ?? ""));
        await login(page, ENGINEER.name, ENGINEER.password);
        const gray = page.getByTestId("station-gray");
        await expect.poll(() => frames(gray, "received"), { timeout: 10_000 }).toBeGreaterThan(0);
        const first = await frames(gray, "received");
        await page.waitForTimeout(3000);
        const received = (await frames(gray, "received")) - first;
        expect(received).toBeGreaterThan(0);
        expect(received).toBeLessThanOrEqual(14);
    } finally {
        await station.control("stop", token);
    }
});
