// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 界面骨架：服务信息、本机不登录按操作工看、登录和退出、服务重启以后重新登录、别的电脑先登录。

import { expect, type Page, test } from "@playwright/test";
import { ENGINEER, lanAddress, TestStation } from "./station";

let station: TestStation;

test.beforeAll(async () => {
    station = await TestStation.start();
});

test.afterAll(async () => {
    await station.dispose();
});

// 内容安全策略挡住了什么（比如 WebSocket 被 connect-src 拦下）都算失败。
function watchPolicyViolations(page: Page): string[] {
    const violations: string[] = [];
    page.on("console", (m) => {
        if (m.text().includes("Content Security Policy")) violations.push(m.text());
    });
    return violations;
}

async function login(page: Page, user: string, password: string): Promise<void> {
    await page.getByLabel("用户名").fill(user);
    await page.getByLabel("密码").fill(password);
    await page.getByRole("button", { name: "登录", exact: true }).last().click();
}

test("本机不登录按操作工看；服务信息页有版本和注册表", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    const errors: string[] = [];
    page.on("pageerror", (e) => errors.push(e.message));
    await page.goto(station.url());

    await expect(page.getByTestId("station-file")).toHaveText("界面测试");
    await expect(page.getByTestId("user")).toHaveText("本机（未登录） · 操作工");
    await expect(page.getByTestId("connection")).toHaveText("已连接");
    await expect(page.getByTestId("run-state")).toHaveText("已停止");
    await expect(page.getByTestId("station-gray")).toContainText("已停止");

    await page.getByRole("button", { name: "服务信息" }).click();
    await expect(page.getByTestId("service-version")).toHaveText(/^\d+\.\d+\.\d+$/);
    await expect(page.getByTestId("api-version")).toHaveText("1");
    await expect(page.getByTestId("plugin-abi")).toHaveText(/^\d+$/);
    await expect(page.getByTestId("operators")).toContainText("example.threshold_count");
    await expect(page.getByTestId("camera-drivers")).toContainText("acquire.test_pattern");
    expect(violations).toEqual([]);
    expect(errors).toEqual([]);
});

test("登录：密码错时提示，登录后显示工程师，退出后回到操作工", async ({ page }) => {
    await page.goto(station.url());
    await page.getByRole("button", { name: "登录" }).click();
    const dialog = page.getByRole("dialog", { name: "登录" });
    await login(page, ENGINEER.name, "wrong-password");
    await expect(dialog.getByRole("alert")).toHaveText("用户名或密码不对");

    await login(page, ENGINEER.name, ENGINEER.password);
    await expect(dialog).toBeHidden();
    await expect(page.getByTestId("user")).toHaveText(`${ENGINEER.name} · 工程师`);
    await expect(page.getByTestId("connection")).toHaveText("已连接");

    // 刷新页面不用重新登录（令牌在 sessionStorage 里）。
    await page.reload();
    await expect(page.getByTestId("user")).toHaveText(`${ENGINEER.name} · 工程师`);

    await page.getByRole("button", { name: "退出登录" }).click();
    await expect(page.getByTestId("user")).toHaveText("本机（未登录） · 操作工");
    await expect(page.getByTestId("connection")).toHaveText("已连接");
});

test("服务重启以后马上提示重新登录（WebSocket 关闭码 4401），按本机操作工接着看", async ({
    page,
}) => {
    await page.goto(station.url());
    await page.getByRole("button", { name: "登录" }).click();
    await login(page, ENGINEER.name, ENGINEER.password);
    await expect(page.getByTestId("user")).toHaveText(`${ENGINEER.name} · 工程师`);

    await station.restart();
    await expect(page.getByTestId("notice")).toContainText("请重新登录", { timeout: 20_000 });
    await expect(page.getByTestId("user")).toHaveText("本机（未登录） · 操作工");
    await expect(page.getByTestId("connection")).toHaveText("已连接");
});

test("服务重启以后，下一次请求提示重新登录，按本机操作工接着看", async ({ page }) => {
    await page.goto(station.url());
    await page.getByRole("button", { name: "登录" }).click();
    await login(page, ENGINEER.name, ENGINEER.password);
    await expect(page.getByTestId("user")).toHaveText(`${ENGINEER.name} · 工程师`);

    await station.restart();
    await page.getByRole("button", { name: "服务信息" }).click();
    await expect(page.getByTestId("notice")).toContainText("请重新登录");
    await expect(page.getByTestId("user")).toHaveText("本机（未登录） · 操作工");
    await expect(page.getByTestId("operators")).toContainText("example.threshold_count");
});

test("别的电脑来的先登录", async ({ page }) => {
    const host = lanAddress();
    test.skip(host === null, "这台机器没有局域网地址");
    const violations = watchPolicyViolations(page);
    await page.goto(station.url(host ?? ""));

    await expect(page.getByRole("heading", { name: "登录" })).toBeVisible();
    await expect(page.getByRole("button", { name: "服务信息" })).toHaveCount(0);
    await expect(page.getByRole("button", { name: "取消" })).toHaveCount(0);
    await login(page, ENGINEER.name, ENGINEER.password);
    await expect(page.getByTestId("user")).toHaveText(`${ENGINEER.name} · 工程师`);
    await expect(page.getByTestId("connection")).toHaveText("已连接");

    await page.getByRole("button", { name: "退出登录" }).click();
    await expect(page.getByRole("heading", { name: "登录" })).toBeVisible();
    expect(violations).toEqual([]);
});
