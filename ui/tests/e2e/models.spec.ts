// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页：列表、详情，流程在用的不能删，截图（1366×768 和 1920×1080，存进测试的输出目录）。用假服务。

import { expect, type Page, test } from "@playwright/test";
import type { ModelInfo } from "../../src/api/types";
import { FakeStation } from "./fakeStation";

const META = {
    name: "孔检测-第1版",
    task: "detect",
    architecture: "rf-detr-nano",
    license: "Apache-2.0",
    source: "界面测试写的，不是真模型",
    input_width: 384,
    input_height: 384,
    input_channels: 3,
    color: "rgb",
    resize: "stretch",
    mean: [0.485, 0.456, 0.406],
    std: [0.229, 0.224, 0.225],
    classes: ["孔", "异物"],
    schema_version: 2,
};
const REPORT = {
    suggested_threshold: 0.43,
    classes: [
        { class: "孔", objects: 40, found: 39, missed: 1, false_alarms: 2, ap50: 0.96 },
        { class: "异物", objects: 12, found: 12, missed: 0, false_alarms: 0, ap50: 0.85 },
    ],
};

async function openModels(page: Page, url: string, token?: string) {
    if (token !== undefined) {
        await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
    }
    await page.goto(url);
    await page.getByRole("button", { name: "模型", exact: true }).click();
}

function fakeModel(name: string, more: Partial<ModelInfo> = {}): ModelInfo {
    return {
        name,
        path: `D:/OpenInspect/一号线/models/${name}/model.onnx`,
        meta: META,
        problem: null,
        evaluation_only: false,
        suggested_threshold: null,
        can_continue: false,
        size_bytes: 113_246_208,
        time: "2026-12-24T12:30:00.000+08:00",
        used_by: [],
        ...more,
    };
}

test.describe("假服务", () => {
    let fake: FakeStation;

    test.beforeEach(async () => {
        fake = await FakeStation.start(["top"]);
        fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
        fake.models = [
            fakeModel("孔检测-第3版", { used_by: ["top"], suggested_threshold: 0.43 }),
            fakeModel("孔检测-第2版"),
            fakeModel("rf-detr-seg-nano-coco", {
                evaluation_only: true,
                meta: {
                    ...META,
                    name: "rf-detr-seg-nano-coco",
                    task: "segment",
                    architecture: "rf-detr-seg-nano",
                    source: "https://github.com/roboflow/rf-detr，官方 COCO 权重，do not ship",
                    classes: ["", "person", "bicycle", "car", "motorcycle", "airplane"],
                },
            }),
            fakeModel("拷坏了的", {
                meta: null,
                problem: { code: "missing_file", message: "model.json is missing" },
            }),
        ];
        fake.reports.set("孔检测-第3版", REPORT);
    });

    test.afterEach(async () => {
        await fake.dispose();
    });

    test("流程在用的不能删；点删除时刚有人用上，说明是哪个工位", async ({ page }) => {
        await openModels(page, fake.url(), "tok-eng");
        const detail = page.getByTestId("model-detail");
        await page.getByRole("button", { name: "孔检测-第3版" }).click();
        await expect(detail.getByRole("button", { name: "删除" })).toBeDisabled();
        await page.route("**/api/v1/models/*", (route) =>
            route.request().method() === "DELETE"
                ? route.fulfill({
                      status: 409,
                      json: {
                          error: {
                              code: "FailedPrecondition",
                              reason: "model_in_use",
                              message: "",
                          },
                          used_by: ["top"],
                      },
                  })
                : route.fallback(),
        );
        await page.getByRole("button", { name: "孔检测-第2版" }).click();
        await detail.getByRole("button", { name: "删除" }).click();
        await page.getByTestId("confirm-dialog").getByRole("button", { name: "删除" }).click();
        await expect(page.getByTestId("model-error")).toHaveText(
            "工位 top 的流程还在用这个模型，现在不能删",
        );
        await page.getByRole("button", { name: "拷坏了的" }).click();
        await expect(detail).toContainText("用不了：目录里缺文件（model.json is missing）");
        await expect(detail.getByRole("button", { name: "下载" })).toBeDisabled();
        await expect(detail.getByRole("button", { name: "删除" })).toBeEnabled();
    });

    for (const viewport of [
        { width: 1366, height: 768 },
        { width: 1920, height: 1080 },
    ]) {
        test.describe(() => {
            test.use({ viewport, deviceScaleFactor: 2 });
            test(`截图：${viewport.width}×${viewport.height}，模型页`, async ({
                page,
            }, testInfo) => {
                await openModels(page, fake.url(), "tok-eng");
                await fake.accept();
                const shot = (name: string) =>
                    page.screenshot({
                        path: testInfo.outputPath(`${name}-${viewport.width}.png`),
                    });
                await page.getByRole("button", { name: "孔检测-第3版" }).click();
                await expect(page.getByTestId("model-results")).toBeVisible();
                await expect(page.getByTestId("models").locator(".evaluation-only")).toHaveCount(1);
                const overflow = await page.evaluate(() => {
                    const root = document.documentElement;
                    return [
                        root.scrollWidth - root.clientWidth,
                        root.scrollHeight - root.clientHeight,
                    ];
                });
                expect(overflow).toEqual([0, 0]);
                await shot("models");
            });
        });
    }
});
