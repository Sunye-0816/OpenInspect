// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 连真 oi_station 的运行中调参数端到端测试（任务 041）：示例流程 count_bright.json + 测试相机，
// 运行中先调高阈值确保件件 OK，再把阈值改低到件件 NG，核对从返回的 from_seq 起判定变了，再点“改回去”恢复 OK。

import { readFileSync } from "node:fs";
import path from "node:path";
import { expect, test } from "@playwright/test";
import type { RecordSummary } from "../../src/api/types";
import { TestStation } from "./station";

test("真的检测服务：运行中把阈值改到 NG，从返回的那一件起判定变了，再改回去恢复 OK", async ({
    page,
}) => {
    const station = await TestStation.start();
    try {
        const token = await station.login();
        const api = async <T>(what: string): Promise<T> => {
            const res = await fetch(`${station.url()}api/v1/${what}`, {
                headers: { Authorization: `Bearer ${token}` },
            });
            if (!res.ok) throw new Error(`${what}: HTTP ${res.status} ${await res.text()}`);
            return (await res.json()) as T;
        };
        const recentRecords = async () =>
            (await api<{ records: RecordSummary[] }>("records?station=gray&limit=100")).records;

        await station.control("start", token);
        await expect
            .poll(async () => (await recentRecords()).length, { timeout: 10_000 })
            .toBeGreaterThanOrEqual(3);

        await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
        await page.goto(station.url());

        // 打开运行画面右侧“调参数”栏。
        const tile = page.getByTestId("station-gray");
        await tile.getByTestId("live-params-open").click();
        const drawer = page.getByTestId("live-params-drawer");
        await expect(drawer).toBeVisible();

        const thresholdInput = drawer.locator('[data-node="count"] [data-param="threshold"] input');
        await expect(thresholdInput).toHaveValue("100");
        const applyBtn = drawer.getByTestId("live-params-apply");
        const appliedBanner = drawer.getByTestId("live-params-applied");

        // 第一步：阈值改到 220（亮块正好 220，不计入，之后件件 OK）。
        await thresholdInput.fill("220");
        await applyBtn.click();
        await expect(appliedBanner).toContainText(/从第 \d+ 件起用新参数/);
        const seqOk = Number(/从第 (\d+) 件/.exec((await appliedBanner.textContent()) ?? "")?.[1]);
        expect(seqOk).toBeGreaterThan(0);

        await expect
            .poll(async () => (await recentRecords()).filter((r) => r.seq >= seqOk).length, {
                timeout: 10_000,
            })
            .toBeGreaterThanOrEqual(4);
        for (const r of (await recentRecords()).filter((r) => r.seq >= seqOk)) {
            expect(r.outcome, `seq ${r.seq} should pass at threshold 220`).toBe("pass");
        }
        await expect(tile.getByTestId("verdict")).toHaveText("OK");

        // 第二步：阈值改到 10（暗底 20~80 全都超过 10，件件 NG）。
        await thresholdInput.fill("10");
        await applyBtn.click();
        await expect(appliedBanner).toContainText(/从第 \d+ 件起用新参数/);
        const seqNg = Number(/从第 (\d+) 件/.exec((await appliedBanner.textContent()) ?? "")?.[1]);
        expect(seqNg).toBeGreaterThan(seqOk);

        await expect
            .poll(async () => (await recentRecords()).filter((r) => r.seq >= seqNg).length, {
                timeout: 10_000,
            })
            .toBeGreaterThanOrEqual(4);
        const afterNg = await recentRecords();
        for (const r of afterNg.filter((r) => r.seq >= seqOk && r.seq < seqNg)) {
            expect(r.outcome, `seq ${r.seq} before swap should still be pass`).toBe("pass");
        }
        for (const r of afterNg.filter((r) => r.seq >= seqNg)) {
            expect(r.outcome, `seq ${r.seq} from swap onward should fail`).toBe("fail");
        }
        await expect(tile.getByTestId("verdict")).toHaveText("NG");

        // 第三步：点“改回去”恢复阈值 220，从返回的下一件起又变回 OK，磁盘文件也改回 220。
        await drawer.getByTestId("live-params-revert").click();
        await expect(drawer.getByTestId("live-params-revert")).toHaveCount(0);
        await expect(appliedBanner).toContainText(/从第 \d+ 件起用新参数/);
        const seqBack = Number(
            /从第 (\d+) 件/.exec((await appliedBanner.textContent()) ?? "")?.[1],
        );
        expect(seqBack).toBeGreaterThan(seqNg);

        await expect
            .poll(async () => (await recentRecords()).filter((r) => r.seq >= seqBack).length, {
                timeout: 10_000,
            })
            .toBeGreaterThanOrEqual(4);
        for (const r of (await recentRecords()).filter((r) => r.seq >= seqBack)) {
            expect(r.outcome, `seq ${r.seq} after revert should be pass`).toBe("pass");
        }
        await expect(tile.getByTestId("verdict")).toHaveText("OK");

        const flowDisk = JSON.parse(
            readFileSync(path.join(station.dir, "count_bright.json"), "utf8"),
        ) as { nodes: { params: { threshold: number } }[] };
        expect(flowDisk.nodes[0]?.params.threshold).toBe(220);

        await station.control("stop", token);
    } finally {
        await station.dispose();
    }
});
