// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 在界面里标注：从只有图片的文件夹开始，画框、画轮廓、说没有目标，改形状、撤销、改类别；存在服务那边的对不对；
// 别人改过、断线。用真服务，看的是数据集目录里的 annotations.json。

import { existsSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import path from "node:path";
import { expect, test } from "@playwright/test";
import {
    addClass,
    AnnotateStation,
    at,
    click,
    drag,
    HEIGHT,
    objects,
    PART,
    status,
    WIDTH,
} from "./annotatePage";
import { watchPolicyViolations } from "./pages";

let site: AnnotateStation;

test.beforeEach(async () => {
    site = await AnnotateStation.start();
});

test.afterEach(async () => {
    await site.station.dispose();
});

test("从只有图片的文件夹开始标：画框、画轮廓、说没有目标，自动存成 COCO", async ({
    page,
}, info) => {
    const violations = watchPolicyViolations(page);
    const source = mkdtempSync(path.join(tmpdir(), "oi-annotate-"));
    const folder = path.join(source, "零件A");
    mkdirSync(path.join(folder, "images"), { recursive: true });
    for (const n of [1, 2, 10]) writeFileSync(path.join(folder, "images", `${n}.png`), PART);

    await site.openDatasets(page);
    await page.getByRole("button", { name: "添加数据集" }).click();
    const dialog = page.getByRole("dialog", { name: "添加数据集" });
    await dialog.getByLabel("文件夹").setInputFiles(folder);
    await expect(dialog.getByTestId("picked-folder")).toContainText("3 张图，没有标注文件");
    await dialog.getByRole("button", { name: "上传" }).click();
    await expect(dialog).toBeHidden();
    rmSync(source, { recursive: true, force: true });

    await page.getByTestId("dataset-detail").getByRole("button", { name: "标注" }).click();
    await expect(page.getByTestId("annotate-progress")).toHaveText("已标 0 / 3 张");
    await expect(page.locator(".annotate-list")).toContainText("1.png没标images/2.png");
    await addClass(page, "孔");
    await addClass(page, "划痕");

    // 画框：新加的类别是选中的那个，数字键换回第一个。
    await page.getByRole("button", { name: "画框" }).click();
    await page.keyboard.press("1");
    await drag(page, [60, 160], [140, 240]);
    await expect(objects(page)).toHaveText(["孔框"]);
    // 画轮廓：回车收尾。
    await page.keyboard.press("2");
    await page.keyboard.press("p");
    for (const [x, y] of [
        [155, 412],
        [560, 472],
        [560, 484],
        [155, 424],
    ] as const) {
        await click(page, x, y);
    }
    await page.screenshot({ path: info.outputPath("annotate-draft.png") });
    await page.keyboard.press("Enter");
    await expect(objects(page)).toHaveText(["孔框", "划痕轮廓"]);
    await expect(status(page)).toHaveText("已存");
    await page.screenshot({ path: info.outputPath("annotate.png") });
    expect(site.objectsOf("images/1.png")).toEqual(["孔 框", "划痕 轮廓"]);
    const { bbox } = site.saved().annotations[0]!;
    for (const [i, want] of [60, 160, 80, 80].entries()) {
        expect(Math.abs(bbox[i]! - want)).toBeLessThan(1.5);
    }
    expect(site.saved().images[0]).toMatchObject({ width: WIDTH, height: HEIGHT });

    // 下一张没有目标；没标的那张不写进去。
    await page.keyboard.press("d");
    await expect(page.locator('.annotate-list [aria-current="true"]')).toContainText("2.png");
    await expect(objects(page)).toHaveCount(0);
    await page.keyboard.press("n");
    await expect(page.getByRole("button", { name: "没有目标", exact: true })).toHaveAttribute(
        "aria-pressed",
        "true",
    );
    await expect(status(page)).toHaveText("已存");
    await expect(page.getByTestId("annotate-progress")).toHaveText("已标 2 / 3 张");
    expect(site.objectsOf("images/2.png")).toEqual([]);
    expect(site.objectsOf("images/10.png")).toBeNull();
    // 再按一下改回没标。
    await page.keyboard.press("n");
    await expect(page.getByTestId("annotate-progress")).toHaveText("已标 1 / 3 张");
    expect(site.objectsOf("images/2.png")).toBeNull();

    // 只看没标的，翻图跳过标好的。
    await page.getByRole("button", { name: "没标", exact: true }).click();
    await expect(page.locator(".annotate-list li")).toHaveCount(2);
    await page.getByRole("button", { name: "下一张" }).click();
    await expect(page.locator('.annotate-list [aria-current="true"]')).toContainText("10.png");
    await page.getByRole("button", { name: "完成" }).click();
    await expect(page.getByRole("dialog")).toHaveCount(0);
    await expect(page.getByTestId("datasets")).toContainText("还没检查");
    expect(violations).toEqual([]);
});

test("改：选中、挪动、拖角、改类别、删、撤销重做；放大以后照样准", async ({ page }) => {
    await site.createDataset({ "1.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    await addClass(page, "划痕");
    await page.keyboard.press("Escape"); // 焦点还在输入框里：不关页面
    await page.getByRole("button", { name: "画框" }).click();
    await drag(page, [100, 100], [200, 200]);
    await page.getByRole("button", { name: "选择", exact: true }).click();

    // 滚轮按光标放大，按住空格拖动挪图。
    await page.mouse.move(...(await at(page, 150, 150)));
    const zoom = () => page.getByTestId("annotate-image").getAttribute("data-zoom").then(Number);
    const before = await zoom();
    await page.mouse.wheel(0, -300);
    await expect.poll(zoom).toBeGreaterThan(before * 1.5);
    await page.keyboard.down("Space");
    await drag(page, [150, 150], [200, 180]);
    await page.keyboard.up("Space");
    await expect(objects(page)).toHaveCount(1);

    const box = () => site.saved().annotations.map((a) => a.bbox.map(Math.round));
    await click(page, 150, 150);
    await expect(objects(page)).toHaveAttribute("aria-pressed", "true");
    await drag(page, [150, 150], [170, 140]);
    await expect.poll(box).toEqual([[120, 90, 100, 100]]);
    await drag(page, [220, 190], [240, 240]);
    await expect.poll(box).toEqual([[120, 90, 120, 150]]);
    await page.keyboard.press("1");
    await expect(objects(page)).toHaveText(["孔框"]);
    await expect.poll(() => site.objectsOf("1.png")).toEqual(["孔 框"]);

    await page.keyboard.press("Delete");
    await expect(objects(page)).toHaveCount(0);
    await expect.poll(() => site.objectsOf("1.png")).toBeNull(); // 删光了是没标，不是良品
    await page.keyboard.press("Control+z");
    await page.keyboard.press("Control+z");
    await expect(objects(page)).toHaveText(["划痕框"]);
    await page.getByRole("button", { name: "重做" }).click();
    await expect.poll(() => site.objectsOf("1.png")).toEqual(["孔 框"]);

    // 轮廓：拖中间的点多一个顶点，双击去掉。
    await page.keyboard.press("0"); // 适应窗口
    await page.keyboard.press("p");
    for (const [x, y] of [
        [300, 300],
        [400, 300],
        [400, 400],
    ] as const)
        await click(page, x, y);
    await click(page, 300, 300); // 点回第一个点收尾
    await expect(objects(page)).toHaveText(["孔框", "孔轮廓"]);
    await page.keyboard.press("v");
    await click(page, 380, 320);
    await drag(page, [350, 350], [320, 380]);
    const outline = () => site.saved().annotations.at(-1)?.segmentation[0]?.map(Math.round);
    await expect.poll(outline).toEqual([300, 300, 400, 300, 400, 400, 320, 380]);
    await page.mouse.dblclick(...(await at(page, 400, 300)));
    await expect.poll(outline).toEqual([300, 300, 400, 400, 320, 380]);
});

test("类别：改名，删掉时连目标一起删；重名的说明原因", async ({ page }) => {
    await site.createDataset({ "1.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    await page.keyboard.press("Tab"); // 离开输入框
    await page.getByRole("button", { name: "画框" }).click();
    await drag(page, [100, 100], [200, 200]);
    await page.getByLabel("新类别的名字").fill("孔");
    await page.getByRole("button", { name: "加上" }).click();
    await expect(page.getByRole("alert")).toContainText("不能重复");
    await page.getByRole("button", { name: "给“孔”改名" }).click();
    await page.getByLabel("类别的新名字").fill("螺丝孔");
    await page.keyboard.press("Enter");
    await expect(objects(page)).toHaveText(["螺丝孔框"]);
    await expect(page.getByRole("alert")).toHaveCount(0);
    expect(site.objectsOf("1.png")).toEqual(["螺丝孔 框"]);

    await page.getByRole("button", { name: "删除“螺丝孔”" }).click();
    const confirm = page.getByTestId("confirm-dialog");
    await expect(confirm).toContainText("1 个目标会一起删掉");
    await confirm.getByRole("button", { name: "删除" }).click();
    await expect(objects(page)).toHaveCount(0);
    await expect(page.getByTestId("annotate-image")).toHaveAttribute("data-image", /800/);
    expect(site.objectsOf("1.png")).toEqual([]);
    await expect(page.getByRole("region", { name: "类别" })).toContainText("先加一个类别");
});

test("别人先改过同一张图、断线：改动不丢，也不悄悄盖掉别人的", async ({ page }) => {
    await site.createDataset({ "1.png": PART, "2.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    await page.getByRole("button", { name: "画框" }).click();
    await drag(page, [100, 100], [200, 200]);
    await expect(status(page)).toHaveText("已存");

    // 另一个人也标了这张。
    await site.putLabels("1.png", []);
    await drag(page, [300, 100], [400, 200]);
    await expect(page.getByRole("alert")).toContainText("别人刚改过这张图");
    await page.keyboard.press("d"); // 没定以前不翻走
    await expect(objects(page)).toHaveCount(2);
    expect(site.objectsOf("1.png")).toEqual([]);
    await page.getByRole("button", { name: "用我的" }).click();
    await expect(page.getByRole("alert")).toHaveCount(0);
    await expect.poll(() => site.objectsOf("1.png")).toEqual(["孔 框", "孔 框"]);

    // 断线：留在这张，连上以后自己存。
    await page.route("**/labels?*", (route) => route.abort());
    await drag(page, [500, 100], [600, 200]);
    await expect(page.getByRole("alert")).toContainText("连不上检测服务");
    await page.getByRole("button", { name: "完成" }).click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "取消" }).click();
    await page.unroute("**/labels?*");
    await expect(status(page)).toHaveText("已存", { timeout: 10_000 });
    expect(site.objectsOf("1.png")).toHaveLength(3);
});

test("传上来的标注没检查过：说明要先检查；坏图也说明", async ({ page }) => {
    await site.createDataset({ "1.png": PART, "1.txt": "0 0.5 0.5 0.1 0.1" }, "yolo");
    await site.createDataset({ "1.png": "不是图片" });
    await site.openDatasets(page);
    const detail = page.getByTestId("dataset-detail");
    await page.getByTestId("datasets").getByRole("button", { name: "yolo" }).click();
    await detail.getByRole("button", { name: "标注" }).click();
    await expect(page.getByRole("alert")).toContainText("检查");
    await page.getByRole("button", { name: "完成" }).click();
    await page.getByTestId("datasets").getByRole("button", { name: "零件A" }).click();
    await detail.getByRole("button", { name: "标注" }).click();
    await expect(page.getByRole("alert")).toContainText("打不开");
    expect(
        existsSync(path.join(site.station.trainingDir, "datasets", "yolo", "files", "1.txt")),
    ).toBe(true);
});

test("别人先标了这张，自己这边删光：不悄悄清掉别人的", async ({ page }) => {
    await site.createDataset({ "1.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    await page.getByRole("button", { name: "画框" }).click();
    await drag(page, [100, 100], [200, 200]);
    await expect(status(page)).toHaveText("已存");
    await site.putLabels("1.png", [{ class_id: 1, box: [300, 300, 50, 50] }]);
    await page.getByRole("button", { name: "删除第 1 个目标" }).click();
    await expect(page.getByRole("alert")).toContainText("别人刚改过这张图");
    expect(site.objectsOf("1.png")).toEqual(["孔 框"]);
    await page.getByRole("button", { name: "用别人的" }).click();
    await expect(page.getByRole("alert")).toHaveCount(0);
    await expect(objects(page)).toHaveText(["孔框"]);
    expect(site.saved().annotations[0]!.bbox).toEqual([300, 300, 50, 50]);
});

test("鼠标还按着就翻了图、删了目标：这一下不算，不会改到别的上面", async ({ page }) => {
    await site.createDataset({ "1.png": PART, "2.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    await site.putLabels("2.png", [{ class_id: 1, box: [300, 300, 50, 50] }]);
    const press = async (from: [number, number], to: [number, number], key: string) => {
        await page.mouse.move(...(await at(page, ...from)));
        await page.mouse.down();
        await page.mouse.move(...(await at(page, ...to)), { steps: 3 });
        await page.keyboard.press(key);
    };
    const release = async () => {
        await page.mouse.move(...(await at(page, 500, 400)));
        await page.mouse.up();
    };
    const current = page.locator('.annotate-list [aria-current="true"]');
    const loaded = expect(page.getByTestId("annotate-image"));

    // 画框画到一半翻到下一张。
    await page.getByRole("button", { name: "画框" }).click();
    await press([100, 100], [200, 200], "d");
    await expect(current).toContainText("2.png");
    await loaded.toHaveAttribute("data-image", `${WIDTH}x${HEIGHT}`);
    await release();
    await expect(objects(page)).toHaveCount(1);

    // 挪到一半按 Delete：后面那个不跟着动。
    await drag(page, [100, 100], [200, 200]);
    await expect(objects(page)).toHaveCount(2);
    await page.keyboard.press("v");
    await press([325, 325], [335, 335], "Delete");
    await release();
    await expect(objects(page)).toHaveCount(1);
    await expect(status(page)).toHaveText("已存");
    expect(site.saved().annotations.map((a) => a.bbox.map(Math.round))).toEqual([
        [100, 100, 100, 100],
    ]);
});

test("在输入框里连按 Esc：不会把标注页关掉", async ({ page }) => {
    await site.createDataset({ "1.png": PART });
    await site.openAnnotate(page);
    await page.getByLabel("新类别的名字").fill("孔");
    for (let i = 0; i < 3; i++) await page.keyboard.press("Escape");
    await expect(page.getByLabel("新类别的名字")).toHaveValue("孔");
    await expect(page.getByTestId("annotate-image")).toBeVisible();
});
