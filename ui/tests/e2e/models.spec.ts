// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页。用真服务：导入、列表、详情、别的页面跟着更新、名字重了改名不重传、下载、删除、操作工只能看。
// 用假服务：流程在用的不能删，截图（1366×768 和 1920×1080，存进测试的输出目录）。

import { existsSync } from "node:fs";
import { readFile } from "node:fs/promises";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import type { ModelInfo } from "../../src/api/types";
import { FakeStation } from "./fakeStation";
import { watchPolicyViolations } from "./pages";
import { TestStation } from "./station";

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
// 服务不检查 model.onnx 能不能推理，内容随便。
const ONNX = Buffer.from(Array.from({ length: 300_000 }, (_, i) => (i * 7) % 256));

function picked(name: string, content: unknown) {
    return {
        name,
        mimeType: "application/octet-stream",
        buffer: Buffer.isBuffer(content) ? content : Buffer.from(JSON.stringify(content)),
    };
}

async function openModels(page: Page, url: string, token?: string) {
    if (token !== undefined) {
        await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
    }
    await page.goto(url);
    await page.getByRole("button", { name: "模型", exact: true }).click();
}

test.describe("真服务", () => {
    let station: TestStation;

    test.beforeEach(async () => {
        station = await TestStation.start();
    });

    test.afterEach(async () => {
        await station.dispose();
    });

    test("导入、改名、下载、删除；操作工的页面跟着更新，但不能改", async ({ page, browser }) => {
        const violations = watchPolicyViolations(page);
        const uploads: string[] = [];
        page.on("request", (r) => {
            const url = new URL(r.url());
            if (r.method() === "POST" && url.pathname === "/api/v1/uploads") {
                uploads.push(url.searchParams.get("name") ?? "");
            }
        });
        const viewer = await browser.newPage();
        await openModels(viewer, station.url());
        await expect(viewer.getByTestId("no-models")).toHaveText("还没有模型。");
        await expect(viewer.getByRole("button", { name: "导入模型" })).toBeHidden();

        await openModels(page, station.url(), await station.login());
        await page.getByRole("button", { name: "导入模型" }).click();
        const dialog = page.getByRole("dialog", { name: "导入模型" });
        const submit = dialog.getByRole("button", { name: "导入" });
        const files = dialog.getByLabel("模型文件");
        await expect(submit).toBeDisabled();
        await files.setInputFiles([picked("model.onnx", ONNX)]);
        await expect(dialog.getByRole("alert")).toHaveText("还缺 model.json");
        await expect(submit).toBeDisabled();
        await files.setInputFiles([
            picked("孔.model.onnx", ONNX),
            picked("model (1).json", META),
            picked("train_report.json", REPORT),
        ]);
        await expect(dialog.getByTestId("import-files").locator("li")).toHaveCount(3);
        await expect(dialog.getByLabel("名字")).toHaveValue("孔检测-第1版");
        await submit.click();
        await expect(dialog).toBeHidden();

        const row = (p: Page, name: string) =>
            p.getByTestId("models").getByRole("row").filter({ hasText: name });
        await expect(row(page, "孔检测-第1版")).toContainText("384 × 384");
        await expect(row(page, "孔检测-第1版")).toContainText("孔、异物");
        const detail = page.getByTestId("model-detail");
        await expect(detail).toContainText("rf-detr-nano");
        await expect(detail).toContainText("0.43");
        await expect(detail.getByTestId("model-results")).toContainText("异物");
        // 操作工的页面靠推送更新；能看详情，没有下载和删除。
        await row(viewer, "孔检测-第1版").click();
        await expect(viewer.getByTestId("model-results")).toBeVisible();
        await expect(viewer.getByRole("button", { name: "下载" })).toBeHidden();
        await expect(viewer.getByRole("button", { name: "删除" })).toBeHidden();

        // 名字重了：改了名字再导入，文件不重传。
        await page.getByRole("button", { name: "导入模型" }).click();
        await files.setInputFiles([picked("model.onnx", ONNX), picked("model.json", META)]);
        uploads.length = 0;
        await submit.click();
        await expect(dialog.getByTestId("import-error")).toHaveText("已经有同名的模型，请换个名字");
        await dialog.getByLabel("名字").fill("孔/检测");
        await submit.click();
        await expect(dialog.getByTestId("import-error")).toContainText("名字不能有");
        await dialog.getByLabel("名字").fill("孔检测-第2版");
        await submit.click();
        await expect(row(page, "孔检测-第2版")).toBeVisible();
        expect(uploads).toEqual(["model.onnx", "model.json"]);

        // 下载：选中的是刚导入的第 2 版，没有训练报告，两个文件，内容一样。
        await expect(detail).toContainText("孔检测-第2版");
        const downloads: { name: string; bytes: Buffer }[] = [];
        page.on("download", (d) => {
            void d.path().then(async (p) => {
                downloads.push({ name: d.suggestedFilename(), bytes: await readFile(p) });
            });
        });
        await detail.getByRole("button", { name: "下载" }).click();
        await expect.poll(() => downloads.length).toBe(2);
        downloads.sort((a, b) => b.name.localeCompare(a.name));
        expect(downloads.map((d) => d.name)).toEqual([
            "孔检测-第2版.model.onnx",
            "孔检测-第2版.model.json",
        ]);
        expect(downloads[0]?.bytes.equals(ONNX)).toBe(true);
        expect(JSON.parse(downloads[1]?.bytes.toString("utf8") ?? "")).toEqual(META);

        const dir = path.join(station.dir, "models", "孔检测-第2版");
        expect(existsSync(dir)).toBe(true);
        await detail.getByRole("button", { name: "删除" }).click();
        await page.getByTestId("confirm-dialog").getByRole("button", { name: "删除" }).click();
        await expect(row(page, "孔检测-第2版")).toBeHidden();
        await expect(row(viewer, "孔检测-第2版")).toBeHidden();
        await expect(row(viewer, "孔检测-第1版")).toBeVisible();
        expect(existsSync(dir)).toBe(false);
        expect(violations).toEqual([]);
        await viewer.close();
    });

    test("model.json 不合格式：服务说明哪里不对，取消后什么也不留", async ({ page }) => {
        await openModels(page, station.url(), await station.login());
        await page.getByRole("button", { name: "导入模型" }).click();
        const dialog = page.getByRole("dialog", { name: "导入模型" });
        await dialog
            .getByLabel("模型文件")
            .setInputFiles([
                picked("model.onnx", ONNX),
                picked("model.json", { ...META, input_width: 0 }),
            ]);
        await dialog.getByRole("button", { name: "导入" }).click();
        await expect(dialog.getByTestId("import-error")).toContainText("input_width");
        const dropped = page.waitForResponse((r) => r.request().method() === "DELETE");
        await dialog.getByRole("button", { name: "取消" }).click();
        expect((await dropped).status()).toBe(204);
        await expect(dialog).toBeHidden();
        await expect(page.getByTestId("no-models")).toBeVisible();
    });
});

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
                await page.getByRole("button", { name: "导入模型" }).click();
                await page
                    .getByLabel("模型文件")
                    .setInputFiles([
                        picked("孔检测-第4版.model.onnx", ONNX),
                        picked("孔检测-第4版.model.json", { ...META, name: "孔检测-第4版" }),
                        picked("train_report.json", REPORT),
                    ]);
                await expect(page.getByTestId("import-files")).toBeVisible();
                await shot("models-import");
            });
        });
    }
});
