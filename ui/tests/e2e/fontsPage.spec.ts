// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页的字模库：看教过的样子、改错字、去掉教坏的、导入、下载、删除，操作工只能看，别人同时改了不会盖掉。
// 用假服务。

import { readFile } from "node:fs/promises";
import { expect, type Page, test } from "@playwright/test";
import type { FakeStation } from "./fakeStation";
import { glyph, startFontStation } from "./fontFlow";

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await startFontStation();
});

test.afterEach(async () => {
    await fake.dispose();
});

async function openFonts(page: Page, token?: string) {
    if (token !== undefined) {
        await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
    }
    await page.goto(fake.url());
    await page.getByRole("button", { name: "模型", exact: true }).click();
    await page.getByRole("tab", { name: "字模库" }).click();
}

const row = (page: Page, name: string) =>
    page.getByTestId("fonts").getByRole("row").filter({ hasText: name });
const chars = (name: string) =>
    fake.fonts
        .get(name)
        ?.content?.glyphs.map((g) => g.char)
        .join("");

test("看教过的样子，改错字、去掉教坏的再存", async ({ page }, testInfo) => {
    fake.putFont("喷码机", [glyph("O"), glyph("1", 2), glyph("0", 5), glyph("1", 9)]);
    fake.putFont("拷坏了的", null);
    await openFonts(page, "tok-eng");
    await expect(row(page, "拷坏了的")).toContainText("用不了");
    await row(page, "喷码机").click();
    const detail = page.getByTestId("font-detail");
    await expect(detail).toContainText("3 种字，4 个样子");
    await expect(detail.locator(".teach-chars")).toHaveCount(3);
    await expect(detail.getByLabel("“1”的样子").locator("li")).toHaveCount(2);

    const first = detail.getByLabel("第 1 个样子是什么字");
    await first.pressSequentially("0");
    await expect(first).toHaveValue("0");
    await detail
        .getByLabel("“1”的样子")
        .locator("li")
        .nth(1)
        .getByRole("button", { name: "去掉" })
        .click();
    await page.screenshot({ path: testInfo.outputPath("fonts.png") });
    await detail.getByRole("button", { name: "存 2 处改动" }).click();
    await expect(detail).toContainText("2 种字，3 个样子");
    expect(chars("喷码机")).toBe("010");
    // 改回原样的不算改动；空着的不能存。
    const second = detail.getByLabel("第 2 个样子是什么字");
    await second.pressSequentially("7");
    await expect(detail.getByRole("button", { name: "存 1 处改动" })).toBeEnabled();
    await second.press("Backspace");
    await expect(detail.getByRole("button", { name: "存 1 处改动" })).toBeDisabled();
    await second.pressSequentially("1");
    await expect(detail.getByRole("button", { name: /处改动/ })).toHaveCount(0);
});

test("手上有没存的改动时别人改了：不盖掉，丢掉改动以后看到新的", async ({ page }) => {
    fake.putFont("激光", [glyph("A")]);
    await openFonts(page, "tok-eng");
    await row(page, "激光").click();
    const detail = page.getByTestId("font-detail");
    await detail.getByLabel("第 1 个样子是什么字").pressSequentially("4");
    fake.putFont("激光", [glyph("A"), glyph("B")]);
    await expect(detail).toContainText("别人刚改过这个文件");
    await expect(detail.getByRole("button", { name: "存 1 处改动" })).toBeDisabled();
    await detail.getByRole("button", { name: "不要改动" }).click();
    await expect(detail.locator(".teach-chars")).toHaveCount(2);
    expect(chars("激光")).toBe("AB");
});

test("下载、删除，再导入回来；重名的写明会换掉", async ({ page }) => {
    fake.putFont("激光", [glyph("A")]);
    fake.putFont("在用的", [glyph("B")]);
    const used = fake.fonts.get("在用的");
    if (used !== undefined) used.info.used_by = ["top"];
    await openFonts(page, "tok-eng");
    await row(page, "在用的").click();
    const detail = page.getByTestId("font-detail");
    await expect(detail).toContainText("top");
    await expect(detail).toContainText("正在运行的工位停下来再开始才用上");
    await expect(detail.getByRole("button", { name: "删除" })).toBeDisabled();

    await row(page, "激光").click();
    const waiting = page.waitForEvent("download");
    await detail.getByRole("button", { name: "下载" }).click();
    const download = await waiting;
    expect(download.suggestedFilename()).toBe("激光.json");
    const file = await readFile(await download.path());
    expect(JSON.parse(file.toString("utf8"))).toEqual(fake.fonts.get("激光")?.content);

    await detail.getByRole("button", { name: "删除" }).click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "删除" }).click();
    await expect(row(page, "激光")).toHaveCount(0);

    await page.getByRole("button", { name: "导入字模" }).click();
    const dialog = page.getByRole("dialog", { name: "导入字模" });
    const input = dialog.getByLabel("字模文件");
    const picked = (name: string, text: string | Buffer) => ({
        name,
        mimeType: "application/json",
        buffer: Buffer.from(text),
    });
    await input.setInputFiles(picked("model.json", '{"name":"x"}'));
    await expect(dialog.getByRole("alert")).toHaveText("model.json 不是字模文件");
    await expect(dialog.getByRole("button", { name: "导入" })).toBeDisabled();
    await input.setInputFiles(picked("激光 (1).json", file));
    await expect(dialog.getByLabel("名字")).toHaveValue("激光");
    await dialog.getByLabel("名字").fill("在用的");
    await expect(dialog.getByRole("status")).toContainText("已经有“在用的”了");
    await dialog.getByRole("button", { name: "换掉" }).click();
    await expect(dialog).toBeHidden();
    expect(chars("在用的")).toBe("A");
    await expect(detail).toContainText("在用的");
});

test("操作工只能看", async ({ page }) => {
    await openFonts(page);
    await expect(page.getByTestId("no-fonts")).toBeVisible();
    fake.putFont("激光", [glyph("A")]);
    await row(page, "激光").click();
    const detail = page.getByTestId("font-detail");
    await expect(detail.locator(".glyph-char")).toHaveText(["A"]);
    await expect(detail.getByRole("textbox")).toHaveCount(0);
    await expect(detail.getByRole("button")).toHaveCount(0);
    await expect(page.getByRole("button", { name: "导入字模" })).toHaveCount(0);
});
