// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 从训练报告里漏检、误报的图直接去改它的标注：真服务，模型是直接放进模型库的。

import { mkdirSync, writeFileSync } from "node:fs";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import { addClass, AnnotateStation, drag, PART, status } from "./annotatePage";

let site: AnnotateStation;

test.beforeEach(async () => {
    site = await AnnotateStation.start();
});

test.afterEach(async () => {
    await site.station.dispose();
});

function addModel(name: string, report: object) {
    const dir = path.join(site.station.dir, "models", name);
    mkdirSync(dir, { recursive: true });
    writeFileSync(path.join(dir, "model.onnx"), "onnx");
    writeFileSync(path.join(dir, "train_report.json"), JSON.stringify(report));
    const meta = {
        architecture: "rf-detr-nano",
        class_id_base: 0,
        classes: ["孔"],
        color_format: "rgb",
        evaluation_only: false,
        input_height: 384,
        input_width: 384,
        keep_aspect: false,
        license: "Apache-2.0",
        max_detections: 300,
        mean: [0.485, 0.456, 0.406],
        name,
        score_threshold: 0.4,
        source: "",
        std: [0.229, 0.224, 0.225],
        task: "detect",
        schema_version: 2,
    };
    writeFileSync(path.join(dir, "model.json"), JSON.stringify(meta));
}

const detail = (page: Page) => page.getByRole("complementary", { name: "模型详情" });

async function openModel(page: Page, name: string) {
    await page.getByRole("tab", { name: "模型库" }).click();
    await page.locator(".model-list").getByRole("button", { name }).click();
    await detail(page).getByText("有漏检、误报的验证图").click();
}

test("训练报告里漏检的图，点一下打开它的标注", async ({ page }) => {
    await site.createDataset({ "1.png": PART, "图/2.png": PART, "图/3.png": PART });
    const problem = { image: "3.png", path: "图/3.png", missed: ["孔"], false_alarms: [] };
    addModel("零件A-第1版", { val_dataset: "零件A", problem_images: [problem] });
    addModel("别处训练的", { problem_images: [{ ...problem, path: undefined }] });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    await page.getByRole("button", { name: "完成" }).click();

    await openModel(page, "零件A-第1版");
    await detail(page).getByRole("button", { name: "图/3.png" }).click();
    const current = page.locator('.annotate-list [aria-current="true"]');
    await expect(current).toContainText("图/3.png");
    await page.getByRole("button", { name: "画框" }).click();
    await drag(page, [100, 100], [200, 200]);
    await expect(status(page)).toHaveText("已存");
    expect(site.objectsOf("图/3.png")).toEqual(["孔 框"]);
    await page.getByRole("button", { name: "完成" }).click();
    await expect(detail(page)).toBeVisible();

    // 不是在这里训练的，不知道图在哪，只写名字。
    await openModel(page, "别处训练的");
    await expect(detail(page)).toContainText("3.png漏 1 个孔");
    await expect(detail(page).getByRole("button", { name: "3.png" })).toHaveCount(0);
});
