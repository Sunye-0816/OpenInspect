// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 真的检测服务上从头走一遍改流程（任务 024 第 8 步）：测试相机先跑几件留下帧；改参数、试跑、保存，检查磁盘上的
// 流程文件和备份；上传样图试跑；改完再开始运行，用的是保存的流程。
// 流程是 tests/data/cli/count_bright.json：数亮于阈值（100）的像素，不超过 10 个合格。测试相机的图是暗背景
// （20~80）上一个亮块（220），平时 3×3，帧号是 4 的倍数时 4×4（tests/test_pattern/test_pattern_camera.cpp）。

import { readdirSync, readFileSync, writeFileSync } from "node:fs";
import path from "node:path";
import { expect, test } from "@playwright/test";
import type { FrameInfo, RunState, SampleInfo } from "../../src/api/types";
import { TestStation } from "./station";

type Json = Record<string, unknown>;

// 黑底上几块亮块，存成 PGM（P5）：服务不带 OpenCV 时也认得（CI 的 ui 作业就是）。
interface Block {
    x: number;
    y: number;
    side: number;
    level: number;
}

function pgm(width: number, height: number, blocks: Block[]): Buffer {
    const pixels = Buffer.alloc(width * height);
    for (const b of blocks) {
        for (let y = b.y; y < b.y + b.side; y++) {
            pixels.fill(b.level, y * width + b.x, y * width + b.x + b.side);
        }
    }
    return Buffer.concat([Buffer.from(`P5\n${width} ${height}\n255\n`, "ascii"), pixels]);
}

function isPoint(v: unknown): boolean {
    const p = v as { x?: unknown; y?: unknown } | undefined;
    return typeof p?.x === "number" && typeof p.y === "number";
}

test("真的检测服务：先跑几件留下帧；改参数、试跑、保存，查文件和备份；上传样图试跑；再开始运行用保存的流程", async ({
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
        const frames = async () =>
            (await api<{ frames: FrameInfo[] }>("stations/gray/frames")).frames;
        const totals = async () => (await api<RunState>("run")).stations[0]?.total;
        const flowPath = path.join(station.dir, "count_bright.json");
        const original = readFileSync(flowPath, "utf8");

        // 跑几件；停止以后留着最近 4 帧（从新到旧）。原来的流程每 4 件有一件超限。
        await station.control("start", token);
        await expect.poll(async () => (await frames()).length, { timeout: 10_000 }).toBe(4);
        await station.control("stop", token);
        expect((await totals())?.fail_count).toBeGreaterThan(0);
        const newest = (await frames())[0];
        if (newest === undefined) throw new Error("no frames");
        const block = newest.frame_id % 4 === 0 ? 16 : 9;

        await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
        await page.goto(station.url());
        await page.getByRole("button", { name: "流程", exact: true }).click();
        await page.getByTestId("flow-edit").click();
        await expect(page.getByTestId("flow-lock-status")).toHaveText(
            "正在改：这个流程锁在你手里，别人这时不能改。",
        );
        await page.getByTestId("flow-try-toggle").click();
        const panel = page.getByTestId("try-panel");
        await expect(panel.locator(".try-choice")).toHaveCount(4);
        await expect(
            panel.getByRole("button", { name: `第 ${newest.seq} 件`, exact: true }),
        ).toHaveAttribute("aria-pressed", "true");
        await expect(page.getByTestId("try-image")).toHaveAttribute("data-image", "320x240");

        // 原样试跑：只有亮块亮于 100。
        const count = page.getByTestId("rf__node-count");
        const result = count.locator(".flow-node-result");
        await page.getByTestId("try-run").click();
        const verdict = block <= 10 ? "合格" : "超限";
        await expect(result).toHaveText(
            new RegExp(`^\\d+\\.\\d ms · bright_pixels ${block} px ${verdict}$`),
        );

        // 阈值改成 220（亮块正好 220，不算），再试跑：一个也没有。试跑不改文件。
        await count.locator(".flow-node-head").click();
        const threshold = page.getByTestId("param-panel").locator('[data-param="threshold"] input');
        await threshold.fill("220");
        await threshold.press("Enter");
        await page.getByTestId("try-run").click();
        await expect(result).toHaveText(/^\d+\.\d ms · bright_pixels 0 px 合格$/);
        expect(readFileSync(flowPath, "utf8")).toBe(original);

        // 保存：文件里只有阈值变了，位置写进 ui；原来的文件备份在数据目录下。
        await page.getByTestId("flow-save").click();
        const saved = page.getByTestId("flow-saved");
        await expect(saved).toHaveText(
            /^保存好了，原来的文件备份在 backups\/\d{8}_\d{6}_\d{3}_flow_gray\.json。$/,
        );
        const backup = /备份在 (\S+)。/.exec((await saved.textContent()) ?? "")?.[1] ?? "";
        expect(readdirSync(path.join(station.dir, "data", "backups"))).toEqual([
            path.basename(backup),
        ]);
        expect(readFileSync(path.join(station.dir, "data", backup), "utf8")).toBe(original);
        const before = JSON.parse(original) as Json;
        const after = JSON.parse(readFileSync(flowPath, "utf8")) as Json;
        for (const key of ["format", "version", "name", "description", "inputs", "outputs"]) {
            expect(after[key], key).toEqual(before[key]);
        }
        const [node] = after.nodes as Json[];
        expect({ ...node, ui: undefined }).toEqual({
            id: "count",
            op: "example.threshold_count",
            params: { threshold: 220, max_count: 10 },
            inputs: { image: "input.image" },
            ui: undefined,
        });
        expect(isPoint(node?.ui)).toBe(true);
        expect(isPoint((after.ui as { inputs?: Json } | undefined)?.inputs?.image)).toBe(true);

        // 上传样图：传好的选上；按保存的阈值只数 240 的那块（5×5 = 25 个），超限。流程没变，用的是上次
        // 加载好的。
        await page.getByTestId("try-file").setInputFiles({
            name: "亮块.pgm",
            mimeType: "image/x-portable-graymap",
            buffer: pgm(64, 48, [
                { x: 8, y: 8, side: 5, level: 240 },
                { x: 40, y: 20, side: 4, level: 150 },
            ]),
        });
        await expect(panel.getByRole("button", { name: "亮块.pgm", exact: true })).toHaveAttribute(
            "aria-pressed",
            "true",
        );
        await expect(page.getByTestId("try-image")).toHaveAttribute("data-image", "64x48");
        await page.getByTestId("try-run").click();
        await expect(result).toHaveText(/^\d+\.\d ms · bright_pixels 25 px 超限$/);
        await expect(page.getByTestId("try-status")).toContainText("用的是上次加载好的流程");
        const samples = (await api<{ samples: SampleInfo[] }>("samples")).samples;
        expect(samples.map((s) => [s.name, s.width, s.height, s.uploaded_by])).toEqual([
            ["亮块.pgm", 64, 48, "eng"],
        ]);

        // 改完；再开始运行：用的是保存的流程，亮块不算，件件合格。
        await page.getByTestId("flow-finish").click();
        await expect(page.getByTestId("flow-edit")).toBeEnabled();
        await station.control("start", token);
        await expect
            .poll(async () => (await totals())?.cycles ?? 0, { timeout: 10_000 })
            .toBeGreaterThanOrEqual(8);
        await station.control("stop", token);
        const total = await totals();
        expect([total?.fail_count, total?.error_count, total?.pass_count]).toEqual([
            0,
            0,
            total?.cycles,
        ]);
    } finally {
        await station.dispose();
    }
});

test("真的检测服务（08/07）：首次运行前重开试跑面板保留样图；磁盘改写 412 后放弃重读再保存", async ({
    page,
}) => {
    const station = await TestStation.start();
    try {
        const token = await station.login();
        const flowPath = path.join(station.dir, "count_bright.json");
        await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
        await page.goto(station.url());
        await page.getByRole("button", { name: "流程", exact: true }).click();
        await page.getByTestId("flow-edit").click();
        await expect(page.getByTestId("flow-lock-status")).toHaveText(
            "正在改：这个流程锁在你手里，别人这时不能改。",
        );

        // 08：未运行过直接开试跑面板，上传样图后重开面板，仍看得到样图并可试跑。
        const toggle = page.getByTestId("flow-try-toggle");
        await toggle.click();
        await expect(page.getByTestId("try-frames-note")).toHaveText(
            "这个工位还没运行过，没有留帧",
        );
        await page.getByTestId("try-file").setInputFiles({
            name: "冷启动样图.pgm",
            mimeType: "image/x-portable-graymap",
            buffer: pgm(64, 48, [{ x: 8, y: 8, side: 3, level: 240 }]),
        });
        await expect(page.getByTestId("try-choices")).toContainText("冷启动样图.pgm");
        await toggle.click();
        await toggle.click();
        await expect(page.getByTestId("try-frames-note")).toHaveText(
            "这个工位还没运行过，没有留帧",
        );
        await expect(page.getByTestId("try-list-error")).toHaveCount(0);
        await expect(page.getByTestId("try-choices")).toContainText("冷启动样图.pgm");
        await page.getByTestId("try-run").click();
        await expect(page.getByTestId("try-status")).toContainText("跑完了");
        await toggle.click();

        // 07：编辑中直接改磁盘文件到 139（不发 config_changed），保存遇 412，放弃后重读到 139，再保存成功。
        await page.getByTestId("rf__node-count").locator(".flow-node-head").click();
        const threshold = page.getByTestId("param-panel").locator('[data-param="threshold"] input');
        await threshold.fill("180");
        await threshold.press("Enter");
        const onDisk = JSON.parse(readFileSync(flowPath, "utf8")) as { nodes: Json[] };
        (onDisk.nodes[0]!.params as Json).threshold = 139;
        writeFileSync(flowPath, `${JSON.stringify(onDisk, null, 2)}\n`, "utf8");

        await page.getByTestId("flow-save").click();
        await expect(page.getByTestId("flow-save-error")).toContainText("别人改过这个流程");
        expect(
            (
                (JSON.parse(readFileSync(flowPath, "utf8")) as { nodes: Json[] }).nodes[0]!
                    .params as Json
            ).threshold,
        ).toBe(139);

        await page.getByTestId("flow-finish").click();
        await page.getByTestId("confirm-dialog").getByRole("button", { name: "丢掉改动" }).click();
        await expect(page.getByTestId("flow-edit")).toBeEnabled();
        await page.getByTestId("flow-edit").click();
        await page.getByTestId("rf__node-count").locator(".flow-node-head").click();
        await expect(threshold).toHaveValue("139");

        await threshold.fill("155");
        await threshold.press("Enter");
        await page.getByTestId("flow-save").click();
        await expect(page.getByTestId("flow-saved")).toBeVisible();
        expect(
            (
                (JSON.parse(readFileSync(flowPath, "utf8")) as { nodes: Json[] }).nodes[0]!
                    .params as Json
            ).threshold,
        ).toBe(155);
    } finally {
        await station.dispose();
    }
});
