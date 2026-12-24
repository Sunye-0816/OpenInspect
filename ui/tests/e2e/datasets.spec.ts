// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页的数据集：选文件夹上传、自动检查、看问题、补文件、删除、传到一半取消。用真服务，检查由假的
// 训练程序（oi_fake_child）给结果。

import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import { watchPolicyViolations } from "./pages";
import { TestStation } from "./station";

let station: TestStation;
let source: string;

// 上传的文件夹：里面的图片不解码，内容随便。
function writeFolder(name: string, files: Record<string, string>): string {
    const dir = path.join(source, name);
    for (const [file, content] of Object.entries(files)) {
        mkdirSync(path.dirname(path.join(dir, file)), { recursive: true });
        writeFileSync(path.join(dir, file), content);
    }
    return dir;
}

function checkResult(ok: boolean, problems: unknown[] = []) {
    return {
        say: {
            type: "result",
            result: {
                ok,
                summary: {
                    images: 3,
                    good_images: 1,
                    skipped_images: 0,
                    has_polygons: true,
                    classes: [
                        { name: "划痕", objects: 4, images: 2 },
                        { name: "压伤", objects: 1, images: 1 },
                    ],
                },
                problem_count: problems.length,
                problems,
            },
        },
    };
}

async function openDatasets(page: Page) {
    const token = await station.login();
    await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
    await page.goto(station.url());
    await page.getByRole("button", { name: "模型", exact: true }).click();
    await page.getByRole("tab", { name: "数据集" }).click();
}

test.beforeEach(async () => {
    station = await TestStation.start();
    await station.installTraining();
    source = mkdtempSync(path.join(tmpdir(), "oi-dataset-"));
});

test.afterEach(async () => {
    await station.dispose();
    rmSync(source, { recursive: true, force: true });
});

test("选文件夹上传，自动检查；有问题的说明在哪，补上文件再检查，最后删掉", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    const folder = writeFolder("零件A", {
        "result.json": "{}",
        "images/0001.png": "a",
        "images/0002.png": "b",
        "images/0003.png": "c",
        "说明.docx": "用不着",
    });
    station.setTrainingScript([
        checkResult(false, [
            { code: "missing_image", file: "result.json", line: null, message: "0004.png" },
            { code: "bad_box", file: "result.json", line: 12, message: "zero width" },
        ]),
    ]);
    await openDatasets(page);
    await expect(page.getByTestId("no-datasets")).toBeVisible();
    await page.getByRole("button", { name: "添加数据集" }).click();
    const dialog = page.getByRole("dialog", { name: "添加数据集" });
    await dialog.getByLabel("文件夹").setInputFiles(folder);
    await expect(dialog.getByTestId("picked-folder")).toHaveText(
        "3 张图，1 个标注文件，共 1 KB；另有 1 个文件用不着，不传",
    );
    await expect(dialog.getByLabel("名字")).toHaveValue("零件A");
    // 换一种用途：要 good 子文件夹。
    await dialog.getByLabel("缺陷检测（良品图，不用标）").check();
    await expect(dialog.getByRole("alert")).toContainText("good");
    await dialog.getByLabel("检测、分割（目标要标出来）").check();
    await dialog.getByRole("button", { name: "上传" }).click();
    await expect(dialog).toBeHidden();

    const files = path.join(station.trainingDir, "datasets", "零件A", "files");
    expect(readFileSync(path.join(files, "images", "0002.png"), "utf8")).toBe("b");
    expect(existsSync(path.join(files, "说明.docx"))).toBe(false);
    const row = page.getByTestId("datasets").getByRole("row").filter({ hasText: "零件A" });
    await expect(row).toContainText("有问题");
    const detail = page.getByTestId("dataset-detail");
    const problems = detail.getByTestId("dataset-problems").getByRole("listitem");
    await expect(problems).toHaveText([
        "标注里写的图不在result.json",
        "框或多边形的数字不对result.json 第 12 行",
    ]);

    // 补上缺的图，自动再检查一遍。
    station.setTrainingScript([checkResult(true)]);
    writeFileSync(path.join(folder, "images", "0004.png"), "d");
    await detail.getByRole("button", { name: "补充文件" }).click();
    const more = page.getByRole("dialog", { name: "补充“零件A”的文件" });
    await more.getByLabel("文件夹").setInputFiles(folder);
    await more.getByRole("button", { name: "上传" }).click();
    await expect(row).toContainText("能用");
    await expect(row).toContainText("划痕、压伤");
    await expect(detail).toContainText("标了轮廓，能训练检测和分割");
    await expect(problems).toHaveCount(0);
    expect(existsSync(path.join(files, "images", "0004.png"))).toBe(true);

    // 名字重了，改个名接着来。
    await page.getByRole("button", { name: "添加数据集" }).click();
    await dialog.getByLabel("文件夹").setInputFiles(folder);
    await dialog.getByRole("button", { name: "上传" }).click();
    await expect(dialog.getByTestId("dataset-error")).toHaveText("已经有同名的数据集，请换个名字");
    await dialog.getByLabel("名字").fill("零件A-2");
    await dialog.getByRole("button", { name: "上传" }).click();
    await expect(page.getByTestId("datasets").locator("tbody tr")).toHaveCount(2);
    await expect(detail).toContainText("零件A-2");

    await detail.getByRole("button", { name: "删除" }).click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "删除" }).click();
    await expect(page.getByTestId("datasets").locator("tbody tr")).toHaveCount(1);
    expect(existsSync(path.join(station.trainingDir, "datasets", "零件A-2"))).toBe(false);
    expect(violations).toEqual([]);
});

test("传到一半取消：什么也不留", async ({ page }) => {
    const folder = writeFolder(
        "零件C",
        Object.fromEntries([
            ["classes.txt", "孔"],
            ...Array.from({ length: 12 }, (_, i) => [`${i}.png`, "x"]),
        ]) as Record<string, string>,
    );
    await openDatasets(page);
    let release = () => {};
    const held = new Promise<void>((resolve) => {
        release = resolve;
    });
    let count = 0;
    await page.route("**/api/v1/training/datasets/*/files?*", async (route) => {
        if (++count > 5) await held;
        await route.continue();
    });
    await page.getByRole("button", { name: "添加数据集" }).click();
    const dialog = page.getByRole("dialog", { name: "添加数据集" });
    await dialog.getByLabel("文件夹").setInputFiles(folder);
    await dialog.getByRole("button", { name: "上传" }).click();
    await expect(dialog).toContainText("正在上传 5 / 13 个文件");
    const dir = path.join(station.trainingDir, "datasets", "零件C");
    expect(existsSync(dir)).toBe(true);
    await dialog.getByRole("button", { name: "取消" }).click();
    release();
    await expect(dialog).toBeHidden();
    expect(existsSync(dir)).toBe(false);
    await expect(page.getByTestId("no-datasets")).toBeVisible();
});
