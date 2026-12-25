// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程的输入跟着工位的相机改（任务 040）。真服务上从一台相机开始，全在界面上配成两台、改流程、运行、看记录、
// 再减回一台；假服务上看共用流程的工位对不上、没登录时怎么说。

import { readFileSync } from "node:fs";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import { FakeStation, flowFile } from "./fakeStation";
import { login, watchPolicyViolations } from "./pages";
import { ENGINEER, GRAY_STATION, TestStation } from "./station";

const mismatch = (page: Page) => page.getByTestId("flow-mismatch");
const matchButton = (page: Page) => page.getByTestId("flow-match-cameras");
const node = (page: Page, id: string) => page.locator(`.react-flow__node[data-id="${id}"]`);

// 一张 32×32 的灰度图，不用 OpenCV 也解得开。
const pgm = (name: string, gray: number) => ({
    name,
    mimeType: "image/x-portable-graymap",
    buffer: Buffer.concat([Buffer.from("P5\n32 32\n255\n"), Buffer.alloc(1024, gray)]),
});

interface FlowContent {
    inputs: unknown;
    nodes: { inputs: unknown }[];
}

test("真服务：一台配成两台，流程跟着改，试跑、运行、看记录，再减回一台，不碰文件", async ({
    page,
}, testInfo) => {
    const violations = watchPolicyViolations(page);
    const server = await TestStation.start([GRAY_STATION]);
    const flow = () =>
        JSON.parse(readFileSync(path.join(server.dir, "count_bright.json"), "utf8")) as FlowContent;
    const dialog = page.getByRole("dialog");
    const pick = page.getByTestId("camera-pick");
    const run = async (cells: string[]) => {
        await page.getByRole("button", { name: "运行", exact: true }).click();
        await page.getByRole("button", { name: "开始运行" }).click();
        await expect(page.getByTestId("run-state")).toHaveText("运行中");
        await expect(page.getByTestId("total")).not.toHaveText("0");
        await expect(page.getByTestId("preview")).toHaveCount(Math.max(cells.length, 1));
        await expect(page.locator(".camera-cell > span")).toHaveText(cells);
        await expect(page.getByTestId("outputs")).toContainText("top · bright_pixels");
        await page.getByRole("button", { name: "停止运行" }).click();
        await expect(page.getByTestId("run-state")).toHaveText("已停止");
    };
    try {
        await page.setViewportSize({ width: 1366, height: 768 });
        await page.goto(server.url());
        await page.getByRole("button", { name: "登录" }).click();
        await login(page, ENGINEER.name, ENGINEER.password);
        await page.getByRole("button", { name: "流程", exact: true }).click();
        await expect(pick).toHaveText("相机：pattern-1");
        await expect(mismatch(page)).toHaveCount(0);

        // 主相机改名，再加一台。
        await pick.click();
        await dialog.getByLabel("相机名", { exact: true }).fill("top");
        await dialog.getByRole("button", { name: "保存" }).click();
        await expect(mismatch(page)).toContainText("image 改成 top，接好的线跟着走。");
        await pick.click();
        await dialog.getByRole("button", { name: "添加相机" }).click();
        await dialog.getByLabel("相机名", { exact: true }).fill("side");
        await dialog.getByLabel("OpenInspect TestPattern").nth(1).check();
        await dialog.getByRole("button", { name: "保存" }).click();
        await expect(pick).toHaveText("相机：2 台");
        await expect(mismatch(page)).toContainText("image 改成 top，接好的线跟着走；加上 side。");
        await expect(matchButton(page)).toBeInViewport({ ratio: 1 });
        await page.screenshot({ path: testInfo.outputPath("flow-mismatch-1366x768.png") });

        // 点一下就锁上、改好；能撤销；点了保存才写进文件。
        await matchButton(page).click();
        await expect(mismatch(page)).toHaveCount(0);
        await expect(page.getByTestId("flow-saved")).toContainText("流程的输入改好了");
        await expect(node(page, "input.top")).toBeVisible();
        await expect(node(page, "input.side")).toBeVisible();
        await expect(page.locator("path.react-flow__edge-path")).toHaveCount(1);
        await page.screenshot({ path: testInfo.outputPath("flow-matched-1366x768.png") });
        expect(flow().inputs).toEqual([{ name: "image", type: "Image" }]);
        await page.getByTestId("flow-undo").click();
        await expect(mismatch(page)).toBeVisible();
        await matchButton(page).click();
        // 每台相机一张样图试跑，再保存。
        await page.getByTestId("flow-try-toggle").click();
        await page.getByTestId("try-file").setInputFiles(pgm("上面.pgm", 40));
        await expect(page.getByLabel("side 样图").locator("option:checked")).toHaveText("上面.pgm");
        const tabs = page.getByTestId("try-panel").getByRole("group", { name: "选择相机" });
        await tabs.getByRole("button", { name: "side" }).click();
        await page.getByTestId("try-file").setInputFiles(pgm("侧面.pgm", 90));
        await expect(page.getByLabel("side 样图").locator("option:checked")).toHaveText("侧面.pgm");
        await expect(page.getByLabel("top 样图").locator("option:checked")).toHaveText("上面.pgm");
        await page.getByTestId("try-run").click();
        await expect(page.getByTestId("try-status")).toContainText("跑完了");
        await expect(page.getByTestId("try-failed")).toHaveCount(0);
        await page.getByTestId("flow-save").click();
        await expect(page.getByTestId("flow-saved")).toContainText("保存好了");
        await page.getByTestId("flow-finish").click();
        expect(flow()).toMatchObject({
            inputs: [
                { name: "top", type: "Image" },
                { name: "side", type: "Image" },
            ],
            nodes: [{ inputs: { image: "input.top" } }],
        });
        await run(["top", "side"]);
        await page.getByRole("button", { name: "记录", exact: true }).click();
        await page.locator("[data-record]").first().click();
        await expect(page.locator(".record-detail")).toContainText("count.measurements");

        // 减回一台：删的是 top，接在它上面的线没法猜该接到哪，去掉，让人自己接。再加一台也不会接到删掉的那台的线上。
        await page.getByRole("button", { name: "流程", exact: true }).click();
        await pick.click();
        await dialog.getByLabel("删除这台相机").check();
        await dialog.getByRole("button", { name: "保存" }).click();
        await expect(pick).toHaveText("相机：pattern-2");
        await expect(mismatch(page)).toContainText("去掉 top 和从它接出去的线。");
        await pick.click();
        await dialog.getByRole("button", { name: "添加相机" }).click();
        await dialog.getByLabel("相机名", { exact: true }).fill("back");
        await dialog.getByLabel("OpenInspect TestPattern").first().check();
        await dialog.getByRole("button", { name: "保存" }).click();
        await expect(mismatch(page)).toContainText("加上 back；去掉 top 和从它接出去的线。");
        await matchButton(page).click();
        await expect(page.locator("path.react-flow__edge-path")).toHaveCount(0);
        // 线没了，保存前查得出来。
        await page.getByTestId("flow-save").click();
        await expect(page.getByTestId("flow-check")).toContainText("节点 count");
        expect(violations).toEqual([]);
    } finally {
        await server.dispose();
    }
});

const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "left", type: "Image" }],
    nodes: [],
};

test("共用流程的工位相机不一样时写明存不上、不给按钮；没登录的只看得到说明", async ({ page }) => {
    const fake = await FakeStation.start(["top", "side"]);
    try {
        fake.run.state = "stopped";
        fake.flows.set("top", flowFile("top", FLOW, ["side"]));
        fake.flows.set("side", flowFile("side", FLOW));
        fake.cameraExtras.set("side", { input: "left" });
        fake.tokens.set("tok", { user: "li", role: "engineer" });
        await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok"));
        await page.goto(fake.url());
        await fake.accept();
        await page.getByRole("button", { name: "流程", exact: true }).click();
        await expect(mismatch(page)).toContainText("left 改成 image，接好的线跟着走。");
        await expect(mismatch(page)).toContainText("工位 side 也用这个流程，相机却不一样");
        await expect(matchButton(page)).toHaveCount(0);
        await page.getByLabel("工位").selectOption("side");
        await expect(page.getByTestId("flow-path")).toBeVisible();
        await expect(mismatch(page)).toHaveCount(0);

        await page.getByRole("button", { name: "退出登录" }).click();
        await fake.accept();
        fake.flows.set("top", flowFile("top", FLOW));
        await page.getByLabel("工位").selectOption("top");
        await expect(mismatch(page)).toContainText("left 改成 image");
        await expect(matchButton(page)).toHaveCount(0);
    } finally {
        await fake.dispose();
    }
});
