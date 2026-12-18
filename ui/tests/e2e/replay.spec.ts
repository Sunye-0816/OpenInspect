// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { readFileSync, writeFileSync } from "node:fs";
import path from "node:path";
import { expect, test } from "@playwright/test";
import { TestStation, patternStation } from "./station";

test("用未保存的参数重跑，工程师对比两边，操作工只看结果", async ({ page, context }) => {
    const server = await TestStation.start([patternStation("top", 1, "Mono8", 640, 480)]);
    try {
        // dev 不支持存图，验证整批跳过。dev-opencv 用真实的 PNG 验证判定和两边输出。
        const build = process.env.OI_BUILD_DIR ?? "../build/dev";
        const png = readFileSync(path.join(build, "CMakeCache.txt"), "utf8").includes(
            "OI_WITH_OPENCV:BOOL=ON",
        );
        if (png) {
            await server.stop();
            const file = path.join(server.dir, "station.json");
            const config = JSON.parse(readFileSync(file, "utf8"));
            config.stations[0].save_images = { when: "all", dir: "png", max_files: 100 };
            writeFileSync(file, JSON.stringify(config));
            // 两个节点都能测量，但流程仅声明 count.measurements。
            const pathFlow = path.join(server.dir, "count_bright.json");
            const flow = JSON.parse(readFileSync(pathFlow, "utf8"));
            flow.nodes.push({ ...flow.nodes[0], id: "intermediate" });
            writeFileSync(pathFlow, JSON.stringify(flow));
            await server.launch();
        }
        const token = await server.login();
        await server.control("start", token);
        await expect
            .poll(
                async () =>
                    (await (await fetch(server.url() + "api/v1/records?outcome=fail")).json())
                        .records.length,
            )
            .toBeGreaterThanOrEqual(2);
        await server.control("stop", token);
        const viewer = await context.newPage();
        await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
        for (const p of [viewer, page]) {
            await p.goto(server.url());
            await p.getByRole("button", { name: "流程", exact: true }).click();
        }
        await viewer.getByRole("button", { name: "重跑结果" }).click();
        await expect(viewer.getByText("开始重跑")).toHaveCount(0);
        await page.getByTestId("flow-edit").click();
        await page.getByTestId("rf__node-count").locator(".flow-node-head").click();
        const max = page.getByLabel("个数上限");
        await max.fill("1000");
        await max.blur();
        await page.getByTestId("flow-try-toggle").click();
        await page.getByText("用记录重跑", { exact: true }).click();
        await expect(page.getByLabel("重跑件数")).toHaveValue("100");
        const post = page.waitForRequest("**/flow/replay");
        await page.getByRole("button", { name: "开始重跑" }).click();
        const req = (await post).postDataJSON();
        expect(req.content.nodes[0].params.max_count).toBe(1000);
        expect(req.records).toMatchObject({
            outcome: ["fail", "error"],
            limit: 100,
            from: expect.any(String),
            to: expect.any(String),
        });
        for (const p of [page, viewer]) {
            await expect(p.getByText("重跑完成")).toBeVisible();
            if (!png) await expect(p.getByText(/跳过 (?:[2-9]|\d{2,}) 件/)).toBeVisible();
            else await expect(p.getByText("NG → OK").first()).toBeVisible();
        }
        if (png) {
            await max.fill("10");
            await max.blur();
            const trial = page.waitForRequest("**/flow/try");
            await page.getByText("NG → OK").first().click();
            const body = (await trial).postDataJSON();
            expect(body.content).toEqual(req.content);
            expect(body.image.record).toBeGreaterThan(0);
            const dialog = page.getByRole("dialog", { name: "重跑对比" });
            await expect(dialog.getByTestId("try-image")).toHaveCount(2);
            for (const side of await dialog.locator("section").all())
                await expect(side.locator("code")).toHaveText(["count.measurements"]);
            await expect(dialog.locator("section").first()).toContainText("超限");
            await expect(dialog.locator("section").last()).toContainText("合格");
        }
    } finally {
        await server.dispose();
    }
});
