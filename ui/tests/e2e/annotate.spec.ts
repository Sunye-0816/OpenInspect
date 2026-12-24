// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 在界面里标注：从只有图片的文件夹开始，画框、画轮廓、说没有目标，改形状、撤销、改类别；存在服务那边的对不对；
// 别人改过、断线。用真服务，看的是数据集目录里的 annotations.json。

import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import { partImage } from "./images";
import { watchPolicyViolations } from "./pages";
import { TestStation } from "./station";

const WIDTH = 800;
const HEIGHT = 600;
const PART = partImage(WIDTH, HEIGHT);

let station: TestStation;
let token: string;

interface Coco {
    images: { id: number; file_name: string; width: number; height: number }[];
    annotations: {
        image_id: number;
        category_id: number;
        bbox: number[];
        segmentation: number[][];
    }[];
    categories: { id: number; name: string }[];
}

function saved(name = "零件A"): Coco {
    const file = path.join(station.trainingDir, "datasets", name, "files", "annotations.json");
    return JSON.parse(readFileSync(file, "utf8")) as Coco;
}

// 一张图存成了什么，例如 ["孔 框", "划痕 轮廓"]；没标时为 null。
function objectsOf(file: string): string[] | null {
    const coco = saved();
    const image = coco.images.find((i) => i.file_name === file);
    if (image === undefined) return null;
    return coco.annotations
        .filter((a) => a.image_id === image.id)
        .map((a) => {
            const name = coco.categories.find((c) => c.id === a.category_id)?.name;
            return `${name} ${a.segmentation.length > 0 ? "轮廓" : "框"}`;
        });
}

async function put(file: string, body: Buffer | string, name = "零件A") {
    const url = `${station.url()}api/v1/training/datasets/${encodeURIComponent(name)}`;
    const res = await fetch(`${url}/files?path=${encodeURIComponent(file)}`, {
        method: "PUT",
        headers: { Authorization: `Bearer ${token}`, "Content-Type": "application/octet-stream" },
        body: typeof body === "string" ? body : new Uint8Array(body),
    });
    expect(res.status).toBe(204);
}

async function createDataset(files: Record<string, Buffer | string>, name = "零件A") {
    const res = await fetch(`${station.url()}api/v1/training/datasets`, {
        method: "POST",
        headers: { Authorization: `Bearer ${token}`, "Content-Type": "application/json" },
        body: JSON.stringify({ name, kind: "labeled" }),
    });
    expect(res.status).toBe(200);
    for (const [file, body] of Object.entries(files)) await put(file, body, name);
}

async function openDatasets(page: Page) {
    await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
    await page.goto(station.url());
    await page.getByRole("button", { name: "模型", exact: true }).click();
    await page.getByRole("tab", { name: "数据集" }).click();
}

async function openAnnotate(page: Page, name = "零件A") {
    await openDatasets(page);
    await page.getByTestId("datasets").getByRole("button", { name }).click();
    await page.getByTestId("dataset-detail").getByRole("button", { name: "标注" }).click();
    await expect(page.getByTestId("annotate-image")).toHaveAttribute(
        "data-image",
        `${WIDTH}x${HEIGHT}`,
    );
}

// 原图上的一点在页面上的位置。
async function at(page: Page, x: number, y: number): Promise<[number, number]> {
    const canvas = page.getByTestId("annotate-image");
    const box = (await canvas.boundingBox())!;
    const [zoom, cx, cy] = await canvas.evaluate((c) =>
        [c.dataset.zoom, c.dataset.cx, c.dataset.cy].map(Number),
    );
    return [box.x + box.width / 2 + (x - cx!) * zoom!, box.y + box.height / 2 + (y - cy!) * zoom!];
}

async function click(page: Page, x: number, y: number) {
    await page.mouse.click(...(await at(page, x, y)));
}

async function drag(page: Page, from: [number, number], to: [number, number]) {
    await page.mouse.move(...(await at(page, ...from)));
    await page.mouse.down();
    await page.mouse.move(...(await at(page, (from[0] + to[0]) / 2, (from[1] + to[1]) / 2)));
    await page.mouse.move(...(await at(page, ...to)));
    await page.mouse.up();
}

async function addClass(page: Page, name: string) {
    await page.getByLabel("新类别的名字").fill(name);
    await page.getByRole("button", { name: "加上" }).click();
    await expect(page.getByRole("button", { name: `给“${name}”改名` })).toBeVisible();
}

const status = (page: Page) => page.getByTestId("annotate-saved");
const objects = (page: Page) =>
    page.getByRole("region", { name: "这张图里的目标" }).locator(".annotate-class");

test.beforeEach(async () => {
    station = await TestStation.start();
    await station.installTraining();
    token = await station.login();
});

test.afterEach(async () => {
    await station.dispose();
});

test("从只有图片的文件夹开始标：画框、画轮廓、说没有目标，自动存成 COCO", async ({
    page,
}, info) => {
    const violations = watchPolicyViolations(page);
    const source = mkdtempSync(path.join(tmpdir(), "oi-annotate-"));
    const folder = path.join(source, "零件A");
    mkdirSync(path.join(folder, "images"), { recursive: true });
    for (const n of [1, 2, 10]) writeFileSync(path.join(folder, "images", `${n}.png`), PART);

    await openDatasets(page);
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
    expect(objectsOf("images/1.png")).toEqual(["孔 框", "划痕 轮廓"]);
    const { bbox } = saved().annotations[0]!;
    for (const [i, want] of [60, 160, 80, 80].entries()) {
        expect(Math.abs(bbox[i]! - want)).toBeLessThan(1.5);
    }
    expect(saved().images[0]).toMatchObject({ width: WIDTH, height: HEIGHT });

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
    expect(objectsOf("images/2.png")).toEqual([]);
    expect(objectsOf("images/10.png")).toBeNull();
    // 再按一下改回没标。
    await page.keyboard.press("n");
    await expect(page.getByTestId("annotate-progress")).toHaveText("已标 1 / 3 张");
    expect(objectsOf("images/2.png")).toBeNull();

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
    await createDataset({ "1.png": PART });
    await openAnnotate(page);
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

    const box = () => saved().annotations.map((a) => a.bbox.map(Math.round));
    await click(page, 150, 150);
    await expect(objects(page)).toHaveAttribute("aria-pressed", "true");
    await drag(page, [150, 150], [170, 140]);
    await expect.poll(box).toEqual([[120, 90, 100, 100]]);
    await drag(page, [220, 190], [240, 240]);
    await expect.poll(box).toEqual([[120, 90, 120, 150]]);
    await page.keyboard.press("1");
    await expect(objects(page)).toHaveText(["孔框"]);
    await expect.poll(() => objectsOf("1.png")).toEqual(["孔 框"]);

    await page.keyboard.press("Delete");
    await expect(objects(page)).toHaveCount(0);
    await expect.poll(() => objectsOf("1.png")).toBeNull(); // 删光了是没标，不是良品
    await page.keyboard.press("Control+z");
    await page.keyboard.press("Control+z");
    await expect(objects(page)).toHaveText(["划痕框"]);
    await page.getByRole("button", { name: "重做" }).click();
    await expect.poll(() => objectsOf("1.png")).toEqual(["孔 框"]);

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
    const outline = () => saved().annotations.at(-1)?.segmentation[0]?.map(Math.round);
    await expect.poll(outline).toEqual([300, 300, 400, 300, 400, 400, 320, 380]);
    await page.mouse.dblclick(...(await at(page, 400, 300)));
    await expect.poll(outline).toEqual([300, 300, 400, 400, 320, 380]);
});

test("类别：改名，删掉时连目标一起删；重名的说明原因", async ({ page }) => {
    await createDataset({ "1.png": PART });
    await openAnnotate(page);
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
    expect(objectsOf("1.png")).toEqual(["螺丝孔 框"]);

    await page.getByRole("button", { name: "删除“螺丝孔”" }).click();
    const confirm = page.getByTestId("confirm-dialog");
    await expect(confirm).toContainText("1 个目标会一起删掉");
    await confirm.getByRole("button", { name: "删除" }).click();
    await expect(objects(page)).toHaveCount(0);
    await expect(page.getByTestId("annotate-image")).toHaveAttribute("data-image", /800/);
    expect(objectsOf("1.png")).toEqual([]);
    await expect(page.getByRole("region", { name: "类别" })).toContainText("先加一个类别");
});

test("别人先改过同一张图、断线：改动不丢，也不悄悄盖掉别人的", async ({ page }) => {
    await createDataset({ "1.png": PART, "2.png": PART });
    await openAnnotate(page);
    await addClass(page, "孔");
    await page.getByRole("button", { name: "画框" }).click();
    await drag(page, [100, 100], [200, 200]);
    await expect(status(page)).toHaveText("已存");

    // 另一个人也标了这张。
    const url = `${station.url()}api/v1/training/datasets/${encodeURIComponent("零件A")}/labels?path=1.png`;
    const headers = { Authorization: `Bearer ${token}` };
    const { revision } = (await (await fetch(url, { headers })).json()) as { revision: string };
    const other = await fetch(url, {
        method: "PUT",
        headers: { ...headers, "Content-Type": "application/json", "If-Match": `"${revision}"` },
        body: JSON.stringify({ width: WIDTH, height: HEIGHT, objects: [] }),
    });
    expect(other.status).toBe(200);
    await drag(page, [300, 100], [400, 200]);
    await expect(page.getByRole("alert")).toContainText("别人刚改过这张图");
    await page.keyboard.press("d"); // 没定以前不翻走
    await expect(objects(page)).toHaveCount(2);
    expect(objectsOf("1.png")).toEqual([]);
    await page.getByRole("button", { name: "用我的" }).click();
    await expect(page.getByRole("alert")).toHaveCount(0);
    await expect.poll(() => objectsOf("1.png")).toEqual(["孔 框", "孔 框"]);

    // 断线：留在这张，连上以后自己存。
    await page.route("**/labels?*", (route) => route.abort());
    await drag(page, [500, 100], [600, 200]);
    await expect(page.getByRole("alert")).toContainText("连不上检测服务");
    await page.getByRole("button", { name: "完成" }).click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "取消" }).click();
    await page.unroute("**/labels?*");
    await expect(status(page)).toHaveText("已存", { timeout: 10_000 });
    expect(objectsOf("1.png")).toHaveLength(3);
});

test("传上来的标注没检查过：说明要先检查；坏图也说明", async ({ page }) => {
    await createDataset({ "1.png": PART, "1.txt": "0 0.5 0.5 0.1 0.1" }, "yolo");
    await createDataset({ "1.png": "不是图片" });
    await openDatasets(page);
    const detail = page.getByTestId("dataset-detail");
    await page.getByTestId("datasets").getByRole("button", { name: "yolo" }).click();
    await detail.getByRole("button", { name: "标注" }).click();
    await expect(page.getByRole("alert")).toContainText("检查");
    await page.getByRole("button", { name: "完成" }).click();
    await page.getByTestId("datasets").getByRole("button", { name: "零件A" }).click();
    await detail.getByRole("button", { name: "标注" }).click();
    await expect(page.getByRole("alert")).toContainText("打不开");
    expect(existsSync(path.join(station.trainingDir, "datasets", "yolo", "files", "1.txt"))).toBe(
        true,
    );
});
