// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { renameSync, writeFileSync } from "node:fs";
import path from "node:path";
import { test, expect, type Page } from "@playwright/test";
import { TestStation, patternStation } from "./station";
import { FakeStation, gradient } from "./fakeStation";

async function openRecords(page: Page) {
    await page.getByRole("button", { name: "记录", exact: true }).click({ timeout: 3000 });
}

test.describe("触摸屏上的延迟说明", () => {
    test.use({ hasTouch: true, viewport: { width: 1366, height: 768 } });

    test("六个工位和记录详情都能点开、关闭", async ({ page }) => {
        const fake = await FakeStation.start(["top", "side", "a", "b", "c", "d"]);
        try {
            await page.goto(fake.url());
            await fake.accept();
            const help = page.getByRole("dialog", { name: "延迟计时范围" });
            const buttons = page.getByRole("button", { name: "延迟 p95 说明" });
            await expect(buttons).toHaveCount(6);
            for (const button of await buttons.all()) {
                const box = await button.boundingBox();
                expect(box?.width).toBeGreaterThanOrEqual(44);
                expect(box?.height).toBeGreaterThanOrEqual(44);
            }
            await buttons.last().tap();
            await expect(help).toContainText("等待其他相机");
            await help.getByRole("button", { name: "关闭" }).tap();
            await expect(help).toBeHidden();
            await openRecords(page);
            await page.locator("[data-record]").first().tap();
            const button = page.getByRole("button", { name: "延迟说明" });
            await expect(button).toBeVisible();
            const box = await button.boundingBox();
            expect(box?.width).toBeGreaterThanOrEqual(44);
            expect(box?.height).toBeGreaterThanOrEqual(44);
            await button.tap();
            await expect(help).toBeVisible();
            await help.getByRole("button", { name: "关闭" }).tap();
            await expect(help).toBeHidden();
        } finally {
            await fake.dispose();
        }
    });
});

test("真服务查询运行记录、翻到底、筛 NG 和库不可用", async ({ page }) => {
    const s = patternStation("top", 1);
    s.features.AcquisitionFrameRate = "100";
    const server = await TestStation.start([s]);
    try {
        const token = await server.login();
        await server.control("start", token);
        await page.goto(server.url());
        const ids = async () =>
            (
                (await (await fetch(server.url() + "api/v1/records?limit=1000")).json()) as {
                    records: { id: number }[];
                }
            ).records.map((r) => r.id);
        await expect.poll(async () => (await ids()).length).toBeGreaterThan(110);
        await openRecords(page);
        const rows = page.locator("[data-record]");
        await expect(rows).toHaveCount(100);
        await server.control("stop", token);
        const all = await ids();
        await page.getByRole("button", { name: "刷新", exact: true }).click();
        await expect(rows.first()).toHaveAttribute("data-record", String(all[0]));
        while ((await rows.count()) < all.length) {
            const n = await rows.count();
            await rows.last().scrollIntoViewIfNeeded();
            await expect.poll(() => rows.count()).toBeGreaterThan(n);
        }
        expect(
            await rows.evaluateAll((rs) => rs.map((r) => Number(r.getAttribute("data-record")))),
        ).toEqual(all);
        await page.getByLabel("不通过").check();
        await expect(rows.first()).toContainText("NG");
        await expect(rows).toHaveCount(all.filter((id) => id % 4 === 0).length);
        await rows.first().click();
        await expect(page.getByText("这件没存图")).toBeVisible();
        await expect(page.getByText("count.measurements")).toBeVisible();
        await server.stop();
        const dir = path.join(server.dir, "data", "records");
        renameSync(dir, dir + "-kept");
        writeFileSync(dir, "blocked");
        await server.launch();
        await page.reload();
        await openRecords(page);
        await expect(page.getByText("记录库打不开，检测照常运行，请看服务日志")).toBeVisible();
    } finally {
        await server.dispose();
    }
});

test("假服务显示图、叠加和缺失提示，操作工看不到试跑按钮", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.recordImage = gradient(800, 600);
        await page.goto(fake.url());
        await fake.accept();
        await openRecords(page);
        const row = page.locator("[data-record]").first();
        await row.click();
        const detail = page.locator(".record-detail");
        await expect(detail).toContainText("48.1 ms");
        await detail.getByRole("button", { name: "延迟说明" }).click();
        const note = page.getByRole("dialog", { name: "延迟计时范围" });
        await expect(note).toContainText("GenTL");
        await expect(note).toContainText("流程结束");
        await expect(note).not.toContainText("p95");
        await note.getByRole("button", { name: "关闭" }).click();
        await expect(note).toBeHidden();
        await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "1");
        await expect(page.getByText("在流程页试跑这张")).toHaveCount(0);
        fake.recordImage = null;
        await page.getByRole("button", { name: "刷新", exact: true }).click();
        await row.click();
        await expect(page.getByText("图已经删了")).toBeVisible();
        await expect(page.getByText("locate.pose")).toBeVisible();
        fake.recordMissing = true;
        await page.getByRole("button", { name: "刷新", exact: true }).click();
        await row.click();
        await expect(page.getByText("这条记录已经删了")).toBeVisible();
    } finally {
        await fake.dispose();
    }
});

test("切换判定后丢掉迟到的旧页，工位文件有错时仍可查询", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    fake.stationFileProblem = { code: "InvalidArgument", message: "bad file" };
    let release = () => {};
    const gate = new Promise<void>((resolve) => {
        release = resolve;
    });
    try {
        await page.route("**/api/v1/records?*", async (route) => {
            if (route.request().url().includes("outcome=fail")) {
                await route.fulfill({ json: { records: [], more: false } });
            } else {
                await gate;
                await route.continue();
            }
        });
        await page.goto(fake.url());
        await fake.accept();
        const initial = page.waitForRequest("**/api/v1/records?*");
        await openRecords(page);
        await initial;
        await page.getByLabel("不通过").check();
        await expect(page.getByText("没有符合条件的记录")).toBeVisible();
        const response = page.waitForResponse("**/api/v1/records?*");
        release();
        await (await response).finished();
        await expect(page.getByLabel("top", { exact: true })).toHaveCount(0);
        await expect(page.locator("[data-record]")).toHaveCount(0);
    } finally {
        release();
        await fake.dispose();
    }
});

test("同一记录切换相机，叠加和放大局部都跟随页签", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.recordImage = gradient(800, 600);
        fake.recordInputs = ["top", "side"];
        fake.recordOutputs["locate.pose"]!.input = "side";
        await page.goto(fake.url());
        await fake.accept();
        await openRecords(page);
        await page.locator("[data-record]").first().click();
        const image = page.getByTestId("try-image");
        await expect(image).toHaveAttribute("data-shapes", "0");
        await page.getByRole("button", { name: "side", exact: true }).click();
        await expect(image).toHaveAttribute("data-shapes", "1");
        const region = page.waitForRequest(
            (r) =>
                r.url().includes("/records/42/region?") &&
                new URL(r.url()).searchParams.get("input") === "side",
        );
        await page.getByTestId("try-zoom-open").click();
        await page.getByText("原图大小", { exact: true }).click();
        await region;
    } finally {
        await fake.dispose();
    }
});
