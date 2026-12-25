// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页的 Python 算子。用真服务和假的 Python：从模板新建、有错时跳到那一行、存好以后流程编辑器里就有；没存的
// 改动不会不声不响丢掉；上传、下载、删除、日志；别人改过的不盖掉；装别的包；工程师只能看；没装、装坏了怎么显示。

import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { readFile } from "node:fs/promises";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import { login, watchPolicyViolations } from "./pages";
import { ADMIN, ENGINEER, TestStation } from "./station";

let station: TestStation;

test.beforeEach(async () => {
    station = await TestStation.start();
});

test.afterEach(async () => {
    await station.dispose();
});

const tab = (page: Page) => page.getByRole("tab", { name: "Python 算子" });
const button = (page: Page, name: string) => page.getByRole("button", { name, exact: true });
const code = (page: Page) => page.getByLabel("脚本", { exact: true });
const row = (page: Page, file: string) =>
    page.getByTestId("python-operators").getByRole("row").filter({ hasText: file });
const flowOf = (op: string) => ({
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [
        { id: "script", op, inputs: { image: "input.image" } },
        { id: "count", op: "example.threshold_count", inputs: { image: "script.image" } },
    ],
    outputs: ["count.measurements"],
});

async function open(page: Page, token?: string) {
    if (token !== undefined) {
        await page.addInitScript((t) => {
            if (sessionStorage.getItem("started") === null) {
                sessionStorage.setItem("openinspect.token", t);
            }
            sessionStorage.setItem("started", "yes"); // 刷新时不再放回旧的
        }, token);
    }
    await page.goto(station.url());
    await button(page, "模型").click();
}

test("从模板新建，有错跳到那一行，存好以后拖进流程，再从流程点回来看", async ({
    page,
}, testInfo) => {
    const violations = watchPolicyViolations(page);
    await station.addPython();
    await page.setViewportSize({ width: 1366, height: 768 });
    await open(page, await station.login(ADMIN));
    await tab(page).click();
    await expect(page.getByTestId("no-scripts")).toContainText("点“新建”");
    await expect(page.locator(".python-versions")).toHaveText("Python 3.12.0、numpy 2.0");

    await button(page, "新建").click();
    const dialog = page.getByRole("dialog", { name: "新建 Python 算子" });
    await dialog.getByLabel("名字").fill("Dark");
    await button(page, "打开编辑").click();
    await expect(dialog.getByRole("alert")).toContainText("小写字母");
    await dialog.getByLabel("名字").fill("dark_spots");
    await dialog.getByLabel(/量尺寸/).check();
    await page.screenshot({ path: testInfo.outputPath("python-new.png") });
    await button(page, "打开编辑").click();
    await expect(code(page)).toHaveValue(/^# 找图里最大的[^]*class MeasureSize/);

    // 假的 Python 说第 3 行有错。回车照着缩进。
    await code(page).fill("import openinspect as oi\n# bad script\nclass A:");
    await code(page).press("End");
    await code(page).press("Enter");
    await code(page).pressSequentially("x = 1");
    await expect(code(page)).toHaveValue(/class A:\n {4}x = 1$/);
    await code(page).press("Control+s");
    const wrong = page.getByTestId("script-error");
    await expect(wrong).toContainText("没存，脚本有错。第 3 行：Oops");
    await expect(page.locator(".code-lines .wrong")).toHaveText("3");
    const selected = () =>
        code(page).evaluate((a: HTMLTextAreaElement) =>
            a.value.slice(a.selectionStart, a.selectionEnd),
        );
    expect(await selected()).toBe("class A:");
    await page.screenshot({ path: testInfo.outputPath("python-error.png") });

    await code(page).fill("plus one\n    pass");
    await button(page, "保存").click();
    await expect(page.getByTestId("script-saved")).toContainText("存好了");
    await expect(button(page, "保存")).toBeDisabled();
    expect(readFileSync(station.scriptPath("dark_spots"), "utf8")).toBe("plus one\n    pass");
    await button(page, "回列表").click();
    await expect(row(page, "dark_spots.py")).toContainText("假的");
    await expect(page.getByTestId("python-detail")).toContainText("python.dark_spots");
    await page.screenshot({ path: testInfo.outputPath("python-list.png") });

    // 流程编辑器里有了，点节点上的“看脚本”回到这里。
    await button(page, "流程").click();
    await page.getByTestId("flow-edit").click();
    const palette = page.getByTestId("flow-palette");
    await expect(palette.getByRole("heading", { name: "自己写的（Python）" })).toBeVisible();
    await palette.locator('[data-op="python.dark_spots"]').click();
    const panel = page.getByTestId("param-panel");
    await expect(panel.locator('[data-param="timeout_ms"]')).toHaveCount(1);
    await page.screenshot({ path: testInfo.outputPath("python-flow.png") });
    await panel.getByRole("button", { name: "看脚本" }).click();
    await button(page, "丢掉改动").click();
    await expect(page.getByTestId("python-detail")).toContainText("python.dark_spots");
    expect(violations).toEqual([]);
});

test("没存的改动：换栏、换页面先问；登录失效时留着，重新登录接着存", async ({ page }) => {
    await station.addPython();
    await station.saveScript("a", "one", await station.login(ADMIN));
    await open(page, await station.login(ADMIN));
    await tab(page).click();
    await row(page, "a.py").click();
    await button(page, "编辑").click();
    await expect(code(page)).toHaveValue("one");
    // 没改就不问。
    await button(page, "回列表").click();
    await button(page, "编辑").click();
    await code(page).fill("two");
    await expect(page.locator(".script-unsaved")).toBeVisible();

    const ask = page.getByTestId("confirm-dialog");
    for (const leave of [
        page.getByRole("tab", { name: "字模库" }),
        button(page, "记录"),
        button(page, "回列表"),
    ]) {
        await leave.click();
        await expect(ask).toContainText("脚本有改动还没保存");
        await ask.getByRole("button", { name: "取消" }).click();
        await expect(code(page)).toHaveValue("two");
    }

    await station.restart(); // 令牌都作废了
    await expect(page.getByLabel("密码")).toBeVisible({ timeout: 15_000 });
    await login(page, ADMIN.name, ADMIN.password);
    await expect(page.getByLabel("密码")).toHaveCount(0);
    await expect(code(page)).toHaveValue("two");
    await button(page, "保存").click();
    await expect(page.getByTestId("script-saved")).toBeVisible();
    expect(readFileSync(station.scriptPath("a"), "utf8")).toBe("two");
    await page.getByRole("tab", { name: "字模库" }).click();
    await expect(page.getByRole("heading", { name: "字模库" })).toBeVisible();
});

test("运行中存：提醒停止再开始才用新的，端口变了提醒看流程；在用的不能删", async ({ page }) => {
    await station.addPython();
    const admin = await station.login(ADMIN);
    await station.saveScript("shift", "plus one", admin);
    writeFileSync(
        path.join(station.dir, "count_bright.json"),
        JSON.stringify(flowOf("python.shift")),
    );
    await station.control("start", admin);
    await open(page, admin);
    await tab(page).click();
    await row(page, "shift.py").click();
    const detail = page.getByTestId("python-detail");
    await expect(button(page, "删除")).toBeDisabled();
    await button(page, "编辑").click();
    await code(page).fill("plus 50, output other");
    await button(page, "保存").click();
    const saved = page.getByTestId("script-saved");
    await expect(saved).toContainText("端口或者参数和原来的不一样了，工位 gray 的流程");
    await expect(saved).toContainText("工位 gray 正在运行，停止再开始才用新的");
    await button(page, "回列表").click();
    await expect(detail).toContainText("用的还是改以前的脚本");
    await station.control("stop", admin);
    await expect(detail).not.toContainText("用的还是改以前的脚本");

    // 在界面外面改过的：打开直接存一次就用上了。
    writeFileSync(station.scriptPath("shift"), "plus one");
    await page.reload();
    await button(page, "模型").click();
    await tab(page).click();
    await expect(row(page, "shift.py")).toContainText("还没用上");
    await row(page, "shift.py").click();
    await expect(detail).toContainText("打开存一次");
    await button(page, "编辑").click();
    await expect(code(page)).toHaveValue("plus one");
    await expect(page.locator(".script-unsaved")).toHaveCount(0);
    await button(page, "保存").click();
    await expect(page.getByTestId("script-saved")).toBeVisible();
    await expect(button(page, "保存")).toBeDisabled();
    await button(page, "回列表").click();
    await expect(row(page, "shift.py")).not.toContainText("还没用上");
});

test("上传（GBK 编码的也行）、下载、日志、删除；别人刚改过的不盖掉", async ({ page }) => {
    await station.addPython();
    const admin = await station.login(ADMIN);
    await open(page, admin);
    await tab(page).click();
    // “点”的 GBK 编码是 B5 E3。
    const gbk = Buffer.concat([
        Buffer.from("# "),
        Buffer.from([0xb5, 0xe3]),
        Buffer.from("\r\nprint a lot"),
    ]);
    await page
        .getByTestId("python-file")
        .setInputFiles({ name: "My Spots.py", mimeType: "text/x-python", buffer: gbk });
    await expect(page.getByLabel("名字")).toHaveValue("my_spots");
    await button(page, "打开编辑").click();
    await expect(code(page)).toHaveValue("# 点\nprint a lot");
    await button(page, "保存").click();
    await expect(page.getByTestId("script-saved")).toBeVisible();
    const download = page.waitForEvent("download");
    await button(page, "下载").click();
    const file = await download;
    expect(file.suggestedFilename()).toBe("my_spots.py");
    expect(await readFile(await file.path(), "utf8")).toBe("# 点\nprint a lot");

    // 打开着的时候别人存了：存不进去，说清楚怎么办。
    await station.saveScript("my_spots", "others", admin);
    await code(page).fill("mine");
    await button(page, "保存").click();
    await expect(page.getByRole("alert")).toContainText("别人刚改过这个脚本");
    expect(readFileSync(station.scriptPath("my_spots"), "utf8")).toBe("others");
    await button(page, "回列表").click();
    await button(page, "丢掉改动").click();

    // 再传一个同名的：写明会换掉。
    await page
        .getByTestId("python-file")
        .setInputFiles({ name: "my_spots.py", mimeType: "", buffer: Buffer.from("three") });
    await expect(page.getByRole("dialog")).toContainText("已经有 my_spots 了，存的时候会换掉它");
    await button(page, "打开编辑").click();
    await button(page, "保存").click();
    await expect(page.getByTestId("script-saved")).toBeVisible();
    await button(page, "回列表").click();

    writeFileSync(path.join(station.dir, "python", ".log", "my_spots.txt"), "第一行\n第二行\n");
    await button(page, "看日志").click();
    await expect(page.getByTestId("job-log")).toHaveText("第一行\n第二行");
    await button(page, "关闭").click();
    await button(page, "删除").click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "删除" }).click();
    await expect(page.getByTestId("no-scripts")).toBeVisible();
});

test("装别的包：缺的补选了再装，原来缺包的脚本就能用；有人要用的删不掉", async ({
    page,
}, testInfo) => {
    await station.addPython();
    writeFileSync(station.scriptPath("needs"), "import extra");
    await station.restart();
    await open(page, await station.login(ADMIN));
    await tab(page).click();
    await expect(row(page, "needs.py")).toContainText("脚本有错");

    await button(page, "装别的包").click();
    const dialog = page.getByRole("dialog", { name: "脚本要用的别的包" });
    await expect(dialog).toContainText("还没有装过别的");
    await expect(dialog).toContainText("--python-version 3.12");
    const wheel = (name: string) => ({ name, mimeType: "", buffer: Buffer.from("wheel") });
    const file = dialog.getByLabel("把下好的 .whl 文件全部选上");
    const picked = dialog.getByTestId("picked-wheels");
    const alert = dialog.getByRole("alert");
    await file.setInputFiles([wheel("numpy-2.5.5.whl")]);
    await expect(alert).toContainText("软件自带");
    await expect(button(page, "安装")).toBeDisabled();
    await file.setInputFiles([wheel("extra-1.0.whl"), wheel("lonely-1.0.whl")]);
    await expect(picked.getByRole("listitem")).toHaveCount(2);
    await button(page, "安装").click();
    await expect(alert).toHaveText("还缺别的包：scipy>=1.14。也下载好，再选上一起装。");

    // 选好的还在。打开选文件的窗口又取消，不关对话框。
    await file.dispatchEvent("cancel", { bubbles: true });
    await file.setInputFiles([wheel("needed-2.0.whl")]);
    await expect(picked.getByRole("listitem")).toHaveCount(3);
    await page.setViewportSize({ width: 1366, height: 768 });
    await page.screenshot({ path: testInfo.outputPath("python-packages.png") });
    await picked
        .getByRole("listitem")
        .filter({ hasText: "lonely" })
        .getByRole("button", { name: "不装" })
        .click();
    await button(page, "安装").click();
    const packages = dialog.getByTestId("packages");
    await expect(packages.getByRole("listitem")).toHaveText([/^extra 1\.0/, /^needed 1\.0/]);
    await expect(picked).toHaveCount(0);

    const remove = async (name: string) => {
        await packages
            .getByRole("listitem")
            .filter({ hasText: name })
            .getByRole("button", { name: "删除" })
            .click();
        await page.getByTestId("confirm-dialog").getByRole("button", { name: "删除" }).click();
    };
    await remove("needed");
    await expect(alert).toHaveText("user 要用它，先删那个");
    await button(page, "关闭").click();
    await expect(row(page, "needs.py")).not.toContainText("脚本有错");

    await button(page, "装别的包").click();
    await remove("extra");
    await expect(packages.getByRole("listitem")).toHaveCount(1);
    await button(page, "关闭").click();
    await expect(row(page, "needs.py")).toContainText("脚本有错");
});

test("正在装包时关掉对话框，照样装完", async ({ page }) => {
    await station.addPython();
    await open(page, await station.login(ADMIN));
    await tab(page).click();
    await button(page, "装别的包").click();
    const dialog = page.getByRole("dialog", { name: "脚本要用的别的包" });
    const wheel = { name: "extra-1.0.whl", mimeType: "", buffer: Buffer.from("wheel") };
    await dialog.getByLabel("把下好的 .whl 文件全部选上").setInputFiles([wheel]);

    let goOn = () => {};
    const closed = new Promise<void>((resolve) => (goOn = resolve));
    await page.route("**/api/v1/python/packages", async (route) => {
        await closed;
        await route.continue();
    });
    const installing = page.waitForRequest("**/api/v1/python/packages");
    await button(page, "安装").click();
    await installing;
    await button(page, "关闭").click();
    await expect(dialog).toHaveCount(0);
    await page.waitForTimeout(300); // 等它把该删的删完
    const answer = page.waitForResponse("**/api/v1/python/packages");
    goOn();
    expect((await answer).status()).toBe(200);
    await button(page, "装别的包").click();
    await expect(dialog.getByTestId("packages").getByRole("listitem")).toHaveText([/^extra 1\.0/]);
});

test("工程师能看脚本和日志，不能改；操作工只看得到列表", async ({ page }) => {
    await station.addPython();
    await station.saveScript("a", "one", await station.login(ADMIN));
    writeFileSync(station.scriptPath("wrong"), "bad script");
    await station.restart();
    await open(page);
    await tab(page).click();
    await expect(row(page, "wrong.py")).toContainText("脚本有错");
    await row(page, "wrong.py").click();
    const detail = page.getByTestId("python-detail");
    await expect(detail).toContainText("第 3 行：Oops");
    await expect(detail.getByRole("button")).toHaveCount(0);
    await expect(button(page, "新建")).toHaveCount(0);

    await button(page, "登录").click();
    await login(page, ENGINEER.name, ENGINEER.password);
    await tab(page).click();
    await row(page, "a.py").click();
    await expect(button(page, "新建")).toHaveCount(0);
    await expect(button(page, "删除")).toHaveCount(0);
    await button(page, "看脚本").click();
    await expect(code(page)).toHaveValue("one");
    await expect(code(page)).not.toBeEditable();
    await expect(button(page, "保存")).toHaveCount(0);
});

test("没装时不显示这一栏，留着脚本的显示原因；装坏了也说明", async ({ page }) => {
    await open(page);
    await expect(page.getByRole("tab", { name: "字模库" })).toBeVisible();
    await expect(tab(page)).toHaveCount(0);

    mkdirSync(path.join(station.dir, "python"));
    writeFileSync(station.scriptPath("old"), "one");
    await page.reload();
    await button(page, "模型").click();
    await tab(page).click();
    await expect(page.getByTestId("python-state")).toContainText("没装 Python 算子");
    await expect(row(page, "old.py")).toBeVisible();

    await station.addPython(true);
    await page.reload();
    await button(page, "模型").click();
    await tab(page).click();
    await expect(page.getByTestId("python-state")).toContainText("起不来，要重新装一次软件");
});
