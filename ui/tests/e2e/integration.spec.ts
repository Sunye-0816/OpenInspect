// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 对接状态和工件编号（接口文档 3.15、3.16）：运行画面上的显示，记录页按编号查。

import { createServer } from "node:http";
import type { AddressInfo } from "node:net";
import { writeFileSync } from "node:fs";
import path from "node:path";
import { expect, test } from "@playwright/test";
import { cycle, FakeStation } from "./fakeStation";
import { GRAY_STATION, TestStation } from "./station";

test("没打开时不显示也不再读，重新连上服务以后再看", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        await page.goto(fake.url());
        const { socket } = await fake.accept();
        await expect(page.getByTestId("station-top")).toBeVisible();
        // 连上（welcome）时会重新看一次，读到没打开就停。
        await expect.poll(() => fake.integrationReads).toBeGreaterThan(0);
        await expect(page.getByTestId("connection")).toHaveText("已连接");
        await page.waitForTimeout(300);
        const reads = fake.integrationReads;
        await page.waitForTimeout(2500);
        expect(fake.integrationReads).toBe(reads);
        await expect(page.getByTestId("integration")).toHaveCount(0);

        fake.integration = {
            config_error: null,
            opcua: { endpoint: "opc.tcp://0.0.0.0:4840", sessions: 1, error: null },
            mes: {
                url: "http://mes/api",
                state: "retrying",
                pending: 37,
                sent: 0,
                rejected: 0,
                last_sent_at: null,
                last_error: { time: "2026-12-23T10:00:00+08:00", record: 9, message: "HTTP 503" },
            },
            plc: null,
        };
        socket.close(1012);
        await fake.accept();
        await expect(page.getByTestId("integration-opcua")).toHaveText(
            "OPC UA 正常，连着 1 个客户端",
        );
        await expect(page.getByTestId("integration-mes")).toHaveText(
            "MES 发不出去，正在重试，积压 37 条（记录 #9：HTTP 503）",
        );
        fake.integration = {
            ...fake.integration,
            mes: { ...fake.integration.mes!, state: "idle" },
        };
        await expect(page.getByTestId("integration-mes")).toContainText("MES 正常");
    } finally {
        await fake.dispose();
    }
});

test("格子上显示这一件的工件编号，没给编号的件不显示，很长的编号不挤掉判定", async ({ page }) => {
    const fake = await FakeStation.start(["顶面相机", "side", "left", "right", "a", "b"]);
    try {
        await page.setViewportSize({ width: 1366, height: 768 });
        await page.goto(fake.url());
        const { socket } = await fake.accept();
        const tile = page.getByTestId("station-顶面相机");
        socket.sendJson(cycle("顶面相机", 1, "pass", {}, "", "SN-中文-1"));
        await expect(tile.getByTestId("part-id")).toHaveText("SN-中文-1");
        socket.sendJson(cycle("顶面相机", 2, "pass"));
        await expect(tile.getByTestId("part-id")).toHaveCount(0);
        socket.sendJson(cycle("顶面相机", 3, "fail", {}, "", "W".repeat(128)));
        await expect(tile.getByTestId("part-id")).toHaveAttribute("title", "W".repeat(128));
        const box = await tile.boundingBox();
        const verdict = await tile.getByTestId("verdict").boundingBox();
        const name = await tile.locator(".station-id").boundingBox();
        expect(verdict!.x + verdict!.width).toBeLessThanOrEqual(box!.x + box!.width);
        expect(name!.width).toBeGreaterThan(50);
    } finally {
        await fake.dispose();
    }
});

test("真服务：写工件编号，推给 MES，运行画面和记录页都看得到", async ({ page }) => {
    const received: { part_id: string | null }[] = [];
    const mes = createServer((req, res) => {
        let body = "";
        req.on("data", (chunk) => (body += chunk));
        req.on("end", () => {
            received.push(JSON.parse(body) as { part_id: string | null });
            res.end();
        });
    });
    await new Promise<void>((resolve) => mes.listen(0, "127.0.0.1", resolve));
    const server = await TestStation.start([GRAY_STATION]);
    try {
        await server.stop();
        writeFileSync(
            path.join(server.dir, "data", "integration.json"),
            JSON.stringify({
                format: "openinspect.integration",
                version: 1,
                device: "AOI-01",
                mes: { url: `http://127.0.0.1:${(mes.address() as AddressInfo).port}/` },
            }),
        );
        await server.launch();
        const token = await server.login();
        await page.goto(server.url());
        await expect(page.getByTestId("integration-mes")).toHaveText("MES 正常");
        await expect(page.getByTestId("integration-opcua")).toHaveCount(0);
        await server.control("start", token);
        await expect(page.getByTestId("run-state")).toHaveText("运行中");
        const id = "SN 中文&1";
        const put = await fetch(`${server.url()}api/v1/stations/gray/part`, {
            method: "PUT",
            headers: { Authorization: `Bearer ${token}`, "Content-Type": "application/json" },
            body: JSON.stringify({ part_id: id }),
        });
        expect(put.status).toBe(200);
        await expect.poll(() => received.filter((m) => m.part_id === id).length).toBe(1);

        await page.getByRole("button", { name: "记录", exact: true }).click();
        const rows = page.locator("[data-record]");
        await expect(rows.first()).toBeVisible();
        const search = page.getByLabel("工件编号");
        await search.fill(` ${id}\t`);
        await search.press("Enter");
        await expect(rows).toHaveCount(1);
        await expect(rows).toContainText(id);
        await rows.click();
        await expect(page.getByText(`工件编号 ${id}`)).toBeVisible();
        await search.fill("SN");
        await search.press("Enter");
        await expect(page.getByText("今天没有这个编号，时间范围改成“全部”再找")).toBeVisible();
        await search.fill("");
        await expect.poll(() => rows.count()).toBeGreaterThan(1);
    } finally {
        await server.dispose();
        mes.closeAllConnections();
        mes.close();
    }
});
