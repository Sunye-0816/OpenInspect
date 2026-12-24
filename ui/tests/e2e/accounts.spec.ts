// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “账号”页（接口文档 3.26），都用真的服务：谁看得到什么，加、改、删账号马上生效，改自己的密码；
// 截图（1280×720、1366×768 和 1920×1080）存进测试的输出目录。

import { type Browser, expect, type Page, test } from "@playwright/test";
import { login, watchPolicyViolations } from "./pages";
import { ADMIN, ENGINEER, GRAY_STATION, TestStation } from "./station";

const openAccounts = (page: Page) =>
    page.getByRole("button", { name: "账号", exact: true }).click();
const dialog = (page: Page) => page.getByRole("dialog");
const message = (page: Page) => page.getByTestId("account-message");
const row = (page: Page, name: string) => page.getByTestId(`user-${name}`);

async function submit(page: Page, button = "保存"): Promise<void> {
    await dialog(page).getByRole("button", { name: button, exact: true }).click();
}

async function signIn(page: Page, server: TestStation, user = ENGINEER): Promise<void> {
    await page.goto(server.url());
    await page.getByRole("button", { name: "登录", exact: true }).click();
    await login(page, user.name, user.password);
    await expect(page.getByTestId("user")).toContainText(user.name);
}

// 另一台电脑上的浏览器：另一份 sessionStorage。
async function otherPage(browser: Browser): Promise<Page> {
    return (await browser.newContext()).newPage();
}

test("管理员加账号、改角色、重设密码、删账号，那边马上要重新登录", async ({ page, browser }) => {
    const server = await TestStation.start([GRAY_STATION]);
    const violations = watchPolicyViolations(page);
    const other = await otherPage(browser);
    try {
        server.addUser(ADMIN, "admin");
        await signIn(page, server, ADMIN);
        await openAccounts(page);
        await expect(row(page, "eng")).toContainText("工程师");
        await expect(row(page, "boss")).toContainText("这是你自己");
        await expect(row(page, "boss").getByRole("button")).toHaveCount(0);

        // 填错的不发出去，都改好才加上。
        const wang = { name: "王五/夜班", password: "wang-password" };
        await page.getByRole("button", { name: "加账号" }).click();
        const problem = dialog(page).getByRole("alert");
        await submit(page, "加上");
        await expect(problem).toHaveText("还没填名字");
        await dialog(page).getByLabel("名字").fill("eng");
        await submit(page, "加上");
        await expect(problem).toHaveText("已经有这个名字");
        await dialog(page).getByLabel("名字").fill(` ${wang.name} `);
        await dialog(page).getByLabel("密码（至少 8 个字符）").fill(wang.password);
        await submit(page, "加上");
        await expect(problem).toHaveText("两遍输的密码不一样");
        await dialog(page).getByLabel("再输一遍").fill(wang.password);
        await submit(page, "加上");
        await expect(message(page)).toHaveText("已加上 王五/夜班（操作工）");
        await expect(row(page, wang.name)).toContainText("操作工");

        // 新账号能登录，角色一改就要重新登录，再登录是新的角色。
        await signIn(other, server, wang);
        await expect(other.getByTestId("user")).toHaveText("王五/夜班 · 操作工");
        await row(page, wang.name).getByRole("button", { name: "改角色" }).click();
        const save = dialog(page).getByRole("button", { name: "保存" });
        await expect(save).toBeDisabled();
        await dialog(page).getByLabel("工程师").check();
        await save.click();
        await expect(message(page)).toHaveText("王五/夜班 现在是工程师");
        await expect(row(page, wang.name)).toContainText("工程师");
        await expect(other.getByTestId("notice")).toContainText("账号改了");
        await expect(other.getByTestId("user")).toHaveText("本机（未登录） · 操作工");
        await signIn(other, server, wang);
        await expect(other.getByRole("button", { name: "开始运行" })).toBeVisible();

        // 重设密码：旧的不能用了。
        await row(page, wang.name).getByRole("button", { name: "重设密码" }).click();
        await dialog(page).getByLabel("新密码（至少 8 个字符）").fill("new-password");
        await dialog(page).getByLabel("再输一遍").fill("new-password");
        await submit(page);
        await expect(message(page)).toContainText("的密码改好了");
        await expect(other.getByTestId("user")).toHaveText("本机（未登录） · 操作工");
        await other.getByRole("button", { name: "登录", exact: true }).click();
        await login(other, wang.name, wang.password);
        await expect(dialog(other).getByRole("alert")).toHaveText("用户名或密码不对");
        await login(other, wang.name, "new-password");
        await expect(other.getByTestId("user")).toHaveText("王五/夜班 · 工程师");

        // 先问再删；删掉以后不能登录。
        const remove = row(page, wang.name).getByRole("button", { name: "删除" });
        await remove.click();
        await page.getByTestId("confirm-dialog").getByRole("button", { name: "取消" }).click();
        await remove.click();
        await page.getByTestId("confirm-dialog").getByRole("button", { name: "删除" }).click();
        await expect(message(page)).toHaveText("已删掉 王五/夜班");
        await expect(row(page, wang.name)).toHaveCount(0);
        await expect(other.getByTestId("user")).toHaveText("本机（未登录） · 操作工");

        // 别处先删掉了（命令行）：说清楚，名单换成新的。
        server.removeUser("eng");
        await row(page, "eng").getByRole("button", { name: "删除" }).click();
        await page.getByTestId("confirm-dialog").getByRole("button", { name: "删除" }).click();
        await expect(message(page)).toHaveText("没删掉 eng：这个账号已经被删了");
        await expect(row(page, "eng")).toHaveCount(0);
        expect(violations).toEqual([]);
    } finally {
        await other.context().close();
        await server.dispose();
    }
});

test("改自己的密码：这里接着能用，别处要重新登录", async ({ page, browser }) => {
    const server = await TestStation.start([GRAY_STATION]);
    const other = await otherPage(browser);
    try {
        // 没登录的不能改，工程师看不到别人的账号。
        await page.goto(server.url());
        await openAccounts(page);
        await expect(page.getByTestId("accounts")).toContainText("现在没有登录");
        await page.getByRole("button", { name: "登录", exact: true }).click();
        await login(page, ENGINEER.name, ENGINEER.password);
        await expect(page.getByTestId("accounts")).toContainText("eng · 工程师");
        await expect(page.getByText("全部账号")).toHaveCount(0);
        await signIn(other, server);

        await page.getByRole("button", { name: "改密码" }).click();
        await submit(page);
        await expect(dialog(page).getByRole("alert")).toHaveText("还没填现在的密码");
        await dialog(page).getByLabel("现在的密码").fill("wrong-password");
        await dialog(page).getByLabel("新密码（至少 8 个字符）").fill("engineer-pass-2");
        await dialog(page).getByLabel("再输一遍").fill("engineer-pass-2");
        await submit(page);
        await expect(dialog(page).getByRole("alert")).toHaveText("现在的密码不对");
        await dialog(page).getByLabel("现在的密码").fill(ENGINEER.password);
        await submit(page);
        await expect(message(page)).toHaveText("密码改好了，下次用新密码登录");

        await expect(other.getByTestId("user")).toHaveText("本机（未登录） · 操作工");
        await page.reload();
        await expect(page.getByTestId("user")).toHaveText("eng · 工程师");
        await page.getByRole("button", { name: "退出登录" }).click();
        await signIn(page, server, { ...ENGINEER, password: "engineer-pass-2" });
    } finally {
        await other.context().close();
        await server.dispose();
    }
});

test("管理员自己被别的管理员删了：提示重新登录；一个账号都没有时说去哪建", async ({ page }) => {
    const server = await TestStation.start([GRAY_STATION]);
    try {
        server.addUser(ADMIN, "admin");
        await signIn(page, server, ADMIN);
        await openAccounts(page);
        await row(page, "eng").getByRole("button", { name: "改角色" }).click();
        await dialog(page).getByLabel("管理员").check();
        server.removeUser(ADMIN.name);
        await submit(page);
        await expect(page.getByTestId("notice")).toContainText("登录已失效");
        await expect(dialog(page)).toHaveCount(0);
        await expect(page.getByTestId("accounts")).toContainText("现在没有登录");

        server.removeUser(ENGINEER.name);
        await page.getByRole("button", { name: "登录", exact: true }).click();
        await login(page, ADMIN.name, ADMIN.password);
        await expect(dialog(page).getByRole("alert")).toContainText("还没有账号");
        await expect(dialog(page).getByRole("alert")).toContainText("添加账号");
    } finally {
        await server.dispose();
    }
});

for (const viewport of [
    { width: 1366, height: 768 },
    { width: 1920, height: 1080 },
    { width: 1280, height: 720 },
]) {
    test(`截图：账号页 ${viewport.width}×${viewport.height}`, async ({ page }, testInfo) => {
        const server = await TestStation.start([GRAY_STATION]);
        try {
            const admin = { ...ADMIN, name: "李主管" };
            server.addUser(admin, "admin");
            server.addUser({ ...ENGINEER, name: "张工" }, "engineer");
            server.addUser({ ...ENGINEER, name: "PLC-1" }, "engineer");
            server.addUser({ ...ENGINEER, name: "夜班操作工" }, "viewer");
            server.addUser({ ...ENGINEER, name: "名字特别长的账号".repeat(4) }, "viewer");
            await page.setViewportSize(viewport);
            await signIn(page, server, admin);
            await openAccounts(page);
            await expect(row(page, "PLC-1")).toBeVisible();
            await page.evaluate(async () => {
                await document.fonts.ready;
            });
            // 横着不用滚，顶栏不换行。
            const main = page.locator("main");
            expect(await main.evaluate((e) => e.scrollWidth - e.clientWidth)).toBe(0);
            expect((await page.locator(".top-bar").boundingBox())!.height).toBeLessThan(70);
            const shot = (part: string) =>
                page.screenshot({
                    path: testInfo.outputPath(
                        `accounts-${viewport.width}x${viewport.height}${part}.png`,
                    ),
                });
            await shot("");
            await page.getByRole("button", { name: "加账号" }).click();
            await dialog(page).getByLabel("名字").fill("王师傅");
            await shot("-add");
            await expect(dialog(page).getByRole("button", { name: "加上" })).toBeInViewport();
            await dialog(page).getByRole("button", { name: "取消" }).click();
            await row(page, "夜班操作工").getByRole("button", { name: "删除" }).click();
            await shot("-remove");
        } finally {
            await server.dispose();
        }
    });
}
