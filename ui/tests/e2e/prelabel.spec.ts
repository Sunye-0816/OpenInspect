// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一批图先自动标，人再一张一张确认：真服务，训练程序是假的，标出什么写在脚本里。

import { readFileSync } from "node:fs";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import { addClass, AnnotateStation, objects, PART, status } from "./annotatePage";
import { watchPolicyViolations } from "./pages";

let site: AnnotateStation;

test.beforeEach(async () => {
    site = await AnnotateStation.start();
});

test.afterEach(async () => {
    await site.station.dispose();
});

const banner = (page: Page) => page.getByTestId("annotate-suggested");
const detail = (page: Page) => page.getByTestId("dataset-detail");
const current = (page: Page) => page.locator('.annotate-list [aria-current="true"]');

// 之后的自动标任务找到的目标：每张图几个框，类别都是 1。
function willFind(found: Record<string, number[][]>) {
    const images = Object.entries(found).map(([file, boxes]) => ({
        path: file,
        width: 800,
        height: 600,
        objects: boxes.map((box, i) => ({
            class_id: 1,
            box,
            polygons: [],
            score: 0.92 - 0.3 * i,
        })),
    }));
    site.station.setTrainingScript([
        { say: { type: "progress", stage: "label", fraction: 0.5 } },
        { write: "suggestions.json", text: JSON.stringify({ images }) },
        { say: { type: "result", result: {} } },
    ]);
}

test("自动标：写英文叫法，标出来的逐张确认、不要", async ({ page }, info) => {
    const violations = watchPolicyViolations(page);
    await site.createDataset({ "1.png": PART, "2.png": PART, "3.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    await addClass(page, "划痕");
    await page.getByRole("button", { name: "没有目标" }).click();
    await expect(status(page)).toHaveText("已存");
    await page.getByRole("button", { name: "完成" }).click();

    // 没有 SAM 3 的权重时说怎么办。
    const open = detail(page).getByRole("button", { name: "自动标" });
    const dialog = page.getByRole("dialog", { name: "自动标“零件A”" });
    await open.click();
    await expect(dialog).toContainText("还没有它的权重");
    await dialog.getByRole("button", { name: "关闭" }).click();

    site.station.addAnnotatorWeights("sam3");
    await open.click();
    await expect(dialog).toContainText("把 2 张没标的图都标一遍");
    const start = dialog.getByRole("button", { name: "开始自动标" });
    await start.click();
    await expect(dialog.getByRole("alert")).toContainText("至少给一个类别");
    await dialog.getByLabel("孔").fill("圆孔");
    await start.click();
    await expect(dialog.getByRole("alert")).toContainText("只认英文");
    await dialog.getByLabel("孔").fill("screw hole");
    await dialog.getByRole("slider").fill("0.4");
    await page.screenshot({ path: info.outputPath("prelabel.png") });
    willFind({
        "2.png": [
            [100, 100, 80, 80],
            [300, 200, 60, 60],
        ],
        "3.png": [[500, 300, 50, 50]],
    });
    await start.click();
    await expect(page.getByTestId("training-bar")).toContainText("在 2 张图里找到 3 个目标");
    const worker = path.join(site.station.trainingDir, "jobs", "1", "worker.json");
    expect(JSON.parse(readFileSync(worker, "utf8"))).toMatchObject({
        images: ["2.png", "3.png"],
        prompts: [{ class_id: 1, text: "screw hole" }],
        threshold: 0.4,
    });

    // 从第一张等着确认的开始；确认以前不算标好的。
    await detail(page).getByRole("button", { name: "标注" }).click();
    await expect(banner(page)).toContainText("自动标出 2 个目标，还没确认");
    await expect(page.getByTestId("annotate-progress")).toHaveText("已标 1 / 3 张，待确认 2 张");
    await expect(current(page)).toContainText("2.png");
    await expect(objects(page)).toHaveText(["孔92% 框", "孔62% 框"]);
    await page.screenshot({ path: info.outputPath("suggested.png") });
    expect(site.objectsOf("2.png")).toBeNull();
    await page.getByRole("button", { name: "待确认", exact: true }).click();
    await page.keyboard.press("Enter");
    await expect(current(page)).toContainText("3.png");
    await expect(banner(page)).toContainText("自动标出 1 个目标");
    expect(site.objectsOf("2.png")).toEqual(["孔 框", "孔 框"]);

    // 都不要，撤销以后还是没确认，再说是良品图。
    await banner(page).getByRole("button", { name: "都不要" }).click();
    await expect(banner(page)).toBeHidden();
    await expect(objects(page)).toHaveCount(0);
    await page.keyboard.press("Control+z");
    await expect(banner(page)).toBeVisible();
    await expect(status(page)).toHaveText("已存");
    expect(site.objectsOf("3.png")).toBeNull();
    await page.keyboard.press("n");
    await expect(banner(page)).toBeHidden();
    await expect(status(page)).toHaveText("已存");
    await expect(page.getByTestId("annotate-progress")).toHaveText("已标 3 / 3 张");
    expect(site.objectsOf("3.png")).toEqual([]);
    await page.getByRole("button", { name: "完成" }).click();
    await open.click();
    await expect(dialog).toContainText("所有的图都标好了");
    expect(violations).toEqual([]);
});

test("标注页开着时自动标做完了：这张空着的马上看得到，改一下就算确认", async ({ page }) => {
    site.station.addAnnotatorWeights("sam3");
    await site.createDataset({ "1.png": PART, "2.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    willFind({
        "1.png": [
            [100, 100, 80, 80],
            [300, 200, 60, 60],
        ],
    });
    const prompts = [{ class_id: 1, text: "hole" }];
    await site.station.startJob({ kind: "prelabel", dataset: "零件A", prompts }, site.token);
    await expect(banner(page)).toContainText("自动标出 2 个目标");
    await page.getByRole("button", { name: "删除第 2 个目标" }).click();
    await expect(banner(page)).toBeHidden();
    await expect(status(page)).toHaveText("已存");
    expect(site.objectsOf("1.png")).toEqual(["孔 框"]);
    await expect(page.getByTestId("annotate-progress")).toHaveText("已标 1 / 2 张");
});

test("一直按着回车：只确认看过的这一张", async ({ page }) => {
    site.station.addAnnotatorWeights("sam3");
    await site.createDataset({ "1.png": PART, "2.png": PART, "3.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    const found = [[100, 100, 80, 80]];
    willFind({ "1.png": found, "2.png": found, "3.png": found });
    const prompts = [{ class_id: 1, text: "hole" }];
    await site.station.startJob({ kind: "prelabel", dataset: "零件A", prompts }, site.token);
    await expect(banner(page)).toContainText("自动标出 1 个目标");
    await page.getByRole("button", { name: "适应窗口" }).focus();
    await page.getByTestId("annotate-image").click({ position: { x: 5, y: 5 } });
    await page.keyboard.down("Enter");
    await expect(current(page)).toContainText("2.png");
    await expect(banner(page)).toBeVisible();
    for (let i = 0; i < 5; i++) await page.keyboard.down("Enter"); // 自动重复的
    await page.keyboard.up("Enter");
    await expect(page.getByTestId("annotate-progress")).toHaveText("已标 1 / 3 张，待确认 2 张");
    await page.keyboard.press("Enter");
    await expect(current(page)).toContainText("3.png");
});
