// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 用标注助手点选、找相同：真服务，助手是假的（tests/oi_station/fake_child.cpp：目标是点过的点往外 20 像素的方块）。

import { rmSync } from "node:fs";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import { addClass, AnnotateStation, at, click, drag, objects, PART, status } from "./annotatePage";
import { watchPolicyViolations } from "./pages";

let site: AnnotateStation;

test.beforeEach(async () => {
    site = await AnnotateStation.start();
});

test.afterEach(async () => {
    await site.station.dispose();
});

const panel = (page: Page) => page.getByRole("region", { name: "标注助手" });
const proposal = (page: Page) => page.getByTestId("proposal");
const accept = (page: Page) => proposal(page).getByRole("button", { name: "收下" });

// 存下来的外框，取整。
const boxes = () => site.saved().annotations.map((a) => a.bbox.map(Math.round));

async function assistant(method: "GET" | "DELETE") {
    const res = await fetch(`${site.station.url()}api/v1/training/assistant`, {
        method,
        headers: { Authorization: `Bearer ${site.token}` },
    });
    return method === "GET" ? ((await res.json()) as { assistant: { state: string } }) : null;
}

test("点一下出轮廓：补上、去掉、退回，收下；拖一个框也行", async ({ page }, info) => {
    const violations = watchPolicyViolations(page);
    site.station.addAnnotatorWeights("sam2.1-tiny");
    await site.createDataset({ "1.png": PART, "2.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    await addClass(page, "划痕");
    expect((await assistant("GET"))?.assistant.state).toBe("off"); // 不用时不开

    await page.getByRole("button", { name: "点选" }).click();
    await expect(panel(page)).toHaveAttribute("data-state", "ready");
    await expect(panel(page)).toContainText("用处理器算");
    await page.keyboard.press("1");
    await click(page, 100, 200);
    await expect(accept(page)).toBeEnabled();
    await click(page, 120, 200);
    await page.mouse.click(...(await at(page, 150, 200)), { button: "right" });
    await expect(accept(page)).toBeEnabled();
    await page.screenshot({ path: info.outputPath("assist.png") });
    await expect(objects(page)).toHaveCount(0); // 没收下的不算
    await page.keyboard.press("Enter");
    await expect(proposal(page)).toBeHidden();
    await expect(objects(page)).toHaveText(["孔轮廓"]);
    await expect(status(page)).toHaveText("已存");
    expect(boxes()).toEqual([[80, 180, 60, 40]]);

    // 接着点下一个：退回一个点；换类别只管没收下的这个。
    await click(page, 300, 420);
    await click(page, 400, 420);
    await page.keyboard.press("Backspace");
    await page.keyboard.press("2");
    await expect(accept(page)).toBeEnabled();
    await accept(page).click();
    await expect(objects(page)).toHaveText(["孔轮廓", "划痕轮廓"]);
    await expect.poll(boxes).toEqual([
        [80, 180, 60, 40],
        [280, 400, 40, 40],
    ]);

    // 拖一个框，Esc 不要了；翻走时没收下的也不要了。
    await drag(page, [500, 100], [600, 300]);
    await expect(accept(page)).toBeEnabled();
    await page.keyboard.press("Escape");
    await expect(proposal(page)).toBeHidden();
    await drag(page, [500, 100], [600, 300]);
    await page.keyboard.press("Enter"); // 还没算好时不收，也不丢
    await expect(accept(page)).toBeEnabled();
    await page.keyboard.press("d");
    await expect(proposal(page)).toBeHidden();
    await expect(objects(page)).toHaveCount(0);
    // 右键点第一下没有目标可去掉；没找出来时说一声。
    await page.mouse.click(...(await at(page, 300, 300)), { button: "right" });
    await expect(proposal(page)).toBeHidden();
    await click(page, 5, 5);
    await expect(proposal(page)).toContainText("没找出目标");
    await expect(accept(page)).toBeDisabled();
    await page.getByRole("button", { name: "完成" }).click();
    expect(boxes()).toHaveLength(2);
    expect(violations).toEqual([]);
});

test("放大了点：助手只看屏幕上那一块，先算好", async ({ page }) => {
    site.station.addAnnotatorWeights("sam2.1-tiny");
    await site.createDataset({ "1.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    const asked: { method: string; region: number[] | null }[] = [];
    page.on("request", (r) => {
        const method = r.url().split("/").at(-1) ?? "";
        if (["prepare", "segment"].includes(method)) {
            const { region } = r.postDataJSON() as { region: number[] | null };
            asked.push({ method, region });
        }
    });
    await page.getByRole("button", { name: "点选" }).click();
    await expect.poll(() => asked).toEqual([{ method: "prepare", region: null }]);
    await page.mouse.move(...(await at(page, 100, 200)));
    await page.mouse.wheel(0, -600);
    await expect.poll(() => asked.length).toBe(2);
    const region = asked[1]!.region!;
    expect(region[2]!).toBeLessThan(400);
    expect(region[0]! <= 100 && region[0]! + region[2]! >= 100).toBe(true);
    // 稍微挪一点，还用算好的那一块。
    await page.keyboard.down("Space");
    await drag(page, [100, 200], [105, 203]);
    await page.keyboard.up("Space");
    await click(page, 100, 200);
    await expect(accept(page)).toBeEnabled();
    expect(asked.slice(2)).toEqual([{ method: "segment", region }]);
});

test("助手被关掉、没起来、没有权重：说清楚，不耽误手画", async ({ page }) => {
    await site.createDataset({ "1.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    await page.keyboard.press("Escape");
    await page.getByRole("button", { name: "点选" }).click();
    await expect(panel(page)).toContainText("还没有助手用的权重");

    // 权重是坏的。
    site.station.addAnnotatorWeights("sam2.1-tiny", "");
    await page.getByRole("button", { name: "画框" }).click();
    await page.getByRole("button", { name: "点选" }).click();
    await expect(panel(page).getByRole("alert")).toContainText("bad weights");
    await expect(panel(page)).toHaveAttribute("data-state", "off");

    // 换成好的，再点就自己打开，打开以后接着算。
    site.station.addAnnotatorWeights("sam2.1-tiny");
    await click(page, 100, 200);
    await expect(accept(page)).toBeEnabled();
    await page.keyboard.press("Enter");
    await expect(objects(page)).toHaveCount(1);

    // 没人用自己退出、被训练关掉了：再点时自己打开。
    await assistant("DELETE");
    await click(page, 300, 200);
    await expect(accept(page)).toBeEnabled();
    await page.keyboard.press("Enter");
    await expect(objects(page)).toHaveCount(2);

    // 断线：连上以后接着看它的状态，不留着旧的说明。
    await panel(page).getByRole("button", { name: "关掉" }).click();
    await expect(panel(page)).toHaveAttribute("data-state", "off");
    let broken = 0;
    await page.route("**/training/assistant", async (route) => {
        const read = route.request().method() === "GET";
        if (read && ++broken <= 2) return route.abort();
        // 第一次读到的还是正在打开。
        const state = read && broken > 3 ? "ready" : "starting";
        const assistant = { state, model: "sam2.1-tiny", device: "cpu", error: null };
        return route.fulfill({ json: { assistant } });
    });
    await panel(page).getByRole("button", { name: "打开" }).click();
    await expect(panel(page).getByRole("alert")).toContainText("连不上");
    await expect(panel(page)).toHaveAttribute("data-state", "ready");
    await expect(panel(page).getByRole("alert")).toHaveCount(0);
    await page.unroute("**/training/assistant");

    // 检测在运行时开不了，手画照样能用。
    await panel(page).getByRole("button", { name: "关掉" }).click();
    await expect(panel(page)).toHaveAttribute("data-state", "off");
    await site.station.control("start", site.token);
    await panel(page).getByRole("button", { name: "打开" }).click();
    await expect(panel(page).getByRole("alert")).toContainText("正在运行");
    await page.keyboard.press("b");
    await drag(page, [500, 100], [600, 200]);
    await expect(objects(page)).toHaveCount(3);
    await expect(status(page)).toHaveText("已存");
    rmSync(path.join(site.station.trainingDir, "weights"), { recursive: true });
});

test("换到点选时正好断线：连上以后再点就打开，不用换工具", async ({ page }) => {
    site.station.addAnnotatorWeights("sam2.1-tiny");
    await site.createDataset({ "1.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    await page.route("**/training/assistant", (route) => route.abort());
    await page.route("**/training/weights", (route) => route.abort());
    await page.getByRole("button", { name: "点选" }).click();
    await expect(panel(page).getByRole("alert")).toContainText("连不上");
    await page.unroute("**/training/assistant");
    await page.unroute("**/training/weights");
    await panel(page).getByRole("button", { name: "打开" }).click();
    await expect(panel(page)).toHaveAttribute("data-state", "ready");
    await expect(panel(page).getByRole("alert")).toHaveCount(0);
    await click(page, 100, 200);
    await expect(accept(page)).toBeEnabled();
});

test("框一个找出相同的：调要多像、去掉找错的、标过的不重复，一起收下", async ({ page }, info) => {
    site.station.addAnnotatorWeights("sam2.1-tiny");
    await site.createDataset({ "1.png": PART });
    await site.openAnnotate(page);
    await addClass(page, "孔");
    await page.keyboard.press("Escape");

    // SAM 2.1 不会找：说明要 SAM 3。
    await page.getByRole("button", { name: "点选" }).click();
    await expect(panel(page)).toHaveAttribute("data-state", "ready");
    await page.getByRole("button", { name: "找相同" }).click();
    await expect(panel(page)).toContainText("还没有它的权重");
    // 有了 SAM 3，换到这个工具就换成它。
    site.station.addAnnotatorWeights("sam3");
    await page.keyboard.press("v");
    await page.keyboard.press("f");
    await expect(panel(page)).toHaveAttribute("data-state", "ready");
    await expect(panel(page).getByLabel("助手用的模型")).toHaveValue("sam3");

    // 假的助手给四个，分数 0.95、0.75、0.55、0.35，一个比一个靠右。
    await drag(page, [60, 160], [140, 240]);
    await expect(proposal(page)).toContainText("找到 3 个");
    const threshold = page.getByLabel("要多像才算");
    await threshold.fill("0.3");
    await expect(proposal(page)).toContainText("找到 4 个");
    await threshold.fill("0.6");
    await expect(accept(page)).toHaveText("收下 2 个");
    await threshold.fill("0.3");
    await click(page, 260, 200);
    await expect(accept(page)).toHaveText("收下 3 个");
    await click(page, 420, 200);
    await click(page, 420, 200); // 点错了，再点一下要回来
    await expect(accept(page)).toHaveText("收下 3 个");
    await page.screenshot({ path: info.outputPath("find.png") });
    await threshold.press("Enter");
    await expect(objects(page)).toHaveText(["孔轮廓", "孔轮廓", "孔轮廓"]);
    await expect.poll(boxes).toEqual([
        [60, 160, 80, 80],
        [380, 160, 80, 80],
        [540, 160, 80, 80],
    ]);
    await page.keyboard.press("Control+z"); // 一步撤销全部
    await expect(objects(page)).toHaveCount(0);
    await page.keyboard.press("Control+y");

    // 再找一遍：标过的不算，只剩去掉的那个。
    await drag(page, [60, 160], [140, 240]);
    await expect(proposal(page)).toContainText("找到 1 个");
    await drag(page, [60, 400], [100, 440]); // 再框一个样子
    await expect(accept(page)).toHaveText("收下 5 个");
    await page.keyboard.press("Backspace");
    await expect(accept(page)).toHaveText("收下 1 个");
    await page.keyboard.press("Escape");
    await expect(proposal(page)).toBeHidden();
    await expect(objects(page)).toHaveCount(3);
});
