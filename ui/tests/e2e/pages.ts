// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 端到端测试里操作页面的小工具。

import type { Page } from "@playwright/test";

// 内容安全策略挡住了什么（比如 WebSocket 被 connect-src 拦下）都算失败。
export function watchPolicyViolations(page: Page): string[] {
    const violations: string[] = [];
    page.on("console", (m) => {
        if (m.text().includes("Content Security Policy")) violations.push(m.text());
    });
    return violations;
}

// 在登录页或登录框里填好名字和密码，点登录。
export async function login(page: Page, user: string, password: string): Promise<void> {
    await page.getByLabel("用户名").fill(user);
    await page.getByLabel("密码").fill(password);
    await page.getByRole("button", { name: "登录", exact: true }).last().click();
}
