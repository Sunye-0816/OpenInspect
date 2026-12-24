// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程里选字模文件：选中后写相对流程文件所在目录的路径，写明教过哪些字；手写的路径认出是哪个文件；
// 别人存了、删了字模，列表跟着变。用假服务。

import { expect, test } from "@playwright/test";
import type { FakeStation } from "./fakeStation";
import { glyph, openReadNode, startFontStation } from "./fontFlow";

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await startFontStation();
});

test.afterEach(async () => {
    await fake.dispose();
});

test("选字模写相对路径，写明教过哪些字，能撤销", async ({ page }, testInfo) => {
    fake.putFont("喷码机 3 号线", [glyph("L"), glyph("0"), glyph("0", 6)]);
    fake.putFont("拷坏了的", null);
    const panel = await openReadNode(page, fake);
    const select = panel.getByLabel("从字模库选");
    const path = panel.getByLabel("字模文件", { exact: true });
    await expect(select.locator("option")).toHaveText(["从字模库选…", "喷码机 3 号线", "拷坏了的"]);

    await select.selectOption("喷码机 3 号线");
    await expect(path).toHaveValue("../fonts/喷码机 3 号线.json");
    await expect(panel).toContainText("教过 2 种字、3 个样子：0L");
    await page.screenshot({ path: testInfo.outputPath("font-picker.png") });

    await select.selectOption("拷坏了的");
    await expect(panel).toContainText("文件用不了（font file is not valid JSON）");
    await page.getByRole("button", { name: "撤销" }).click();
    await expect(select).toHaveValue("喷码机 3 号线");

    await path.fill("D:\\OpenInspect\\一号线\\fonts\\拷坏了的.json");
    await path.press("Enter");
    await expect(select).toHaveValue("拷坏了的");
    await path.fill("别处/字模.json");
    await path.press("Enter");
    await expect(select).toHaveValue("");
    await expect(panel.getByTestId("font-picker").locator("p")).toHaveCount(0);
});

test("别人存了、删了字模，列表跟着变", async ({ page }) => {
    const panel = await openReadNode(page, fake);
    const select = panel.getByLabel("从字模库选");
    await expect(select).toBeDisabled();
    await expect(select).toContainText("字模库里还没有字模");

    fake.putFont("激光", [glyph("A")]);
    await select.selectOption("激光");
    await expect(panel).toContainText("教过 1 种字、1 个样子：A");
    fake.putFont("激光", [glyph("A"), glyph("B")]);
    await expect(panel).toContainText("教过 2 种字、2 个样子：AB");
});
