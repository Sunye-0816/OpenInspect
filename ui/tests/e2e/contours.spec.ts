// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { expect, test, type Locator } from "@playwright/test";
import {
    cycle,
    encodeImage,
    FakeStation,
    flowFile,
    tryResult,
    type FakeImage,
} from "./fakeStation";

// 只用合成的灰度垫片。内外环故意同向，按绕数填充会把孔涂黄。
const size = { width: 800, height: 600, channels: 1 } as const;
const washer: FakeImage = {
    ...size,
    render(w, h) {
        const pixels = new Uint8Array(w * h);
        for (let y = 0; y < h; y++) {
            for (let x = 0; x < w; x++) {
                const dx = (x * 800) / w - 400,
                    dy = (y * 600) / h - 300;
                const r = Math.hypot(dx, dy);
                const metal = 135 + 38 * Math.cos(2 * Math.atan2(dy, dx)) + 8 * Math.sin(r * 1.5);
                pixels[y * w + x] = r >= 80 && r <= 200 ? metal : 42 + Math.round((12 * x) / w);
            }
        }
        return pixels;
    },
};

function ring(radius: number) {
    return Array.from({ length: 100 }, (_, i) => {
        const t = (2 * Math.PI * i) / 100;
        return [Math.round(400 + radius * Math.cos(t)), Math.round(300 + radius * Math.sin(t))];
    }).flat();
}

const detections = {
    type: "std::vector<Detection>",
    value: [
        {
            class_id: 1,
            class_name: "垫片",
            confidence: 0.97,
            box: { kind: "rect", cx: 400, cy: 300, width: 400, height: 400, angle_deg: 0 },
            mask: { x: 200, y: 100, width: 401, height: 401, channels: 1, depth: "u8" },
            contours: [ring(80), ring(200)],
        },
    ],
};
const outputs = { "segment.detections": detections };

async function checkWasher(canvas: Locator) {
    // 灰度图上只有叠加的黄色会使红蓝通道分开。依次检查孔心、填色、外轮廓和不应画框的左上角。
    await expect
        .poll(() =>
            canvas.evaluate((c: HTMLCanvasElement) => {
                const scale = Math.min(c.width / 800, c.height / 600);
                const ctx = c.getContext("2d")!;
                function color(x: number, y: number) {
                    const px = Math.round(c.width / 2 + (x - 399.5) * scale);
                    const py = Math.round(c.height / 2 + (y - 299.5) * scale);
                    const data = ctx.getImageData(px - 2, py - 2, 5, 5).data;
                    let diff = 0;
                    for (let i = 0; i < data.length; i += 4)
                        diff = Math.max(diff, data[i]! - data[i + 2]!);
                    return diff;
                }
                return [
                    color(400, 300),
                    Math.abs(color(540, 300) - 46) <= 2,
                    color(600, 300) > 150,
                    color(200, 100),
                ];
            }),
        )
        .toEqual([0, true, true, 0]);
}

for (const viewport of [
    { width: 1366, height: 768 },
    { width: 1920, height: 1080 },
]) {
    test("运行、试跑和记录显示带孔轮廓 " + viewport.width, async ({ page }, info) => {
        const fake = await FakeStation.start(["top"]);
        try {
            const id = "segment",
                op = "segment.rf_detr";
            fake.registry = {
                operators: [
                    {
                        name: op,
                        label: "实例分割（RF-DETR-Seg）",
                        version: "0.1.0",
                        license: "Apache-2.0",
                        summary: "Synthetic segmentation",
                        side_effects: false,
                        params: [],
                        inputs: [{ name: "image", type: "Image", label: "图像" }],
                        outputs: [{ name: "detections", type: detections.type, label: "检测结果" }],
                    },
                ],
                backends: [],
                camera_drivers: [],
            };
            fake.flows.set(
                "top",
                flowFile("top", {
                    format: "openinspect.flow",
                    version: 1,
                    inputs: [{ name: "image", type: "Image" }],
                    nodes: [{ id, op, inputs: { image: "input.image" } }],
                }),
            );
            fake.frames.set("top", [
                {
                    info: {
                        ...size,
                        seq: 7,
                        frame_id: 7,
                        time: "2026-12-11T09:00:00.000+08:00",
                        depth: "u8",
                    },
                    image: washer,
                },
            ]);
            fake.recordImage = washer;
            fake.recordOutputs = outputs;
            fake.tryReply = (_, body) => ({
                status: 200,
                body: tryResult(body, size, { segment: { detections } }),
            });
            fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
            await page.setViewportSize(viewport);
            await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
            await page.goto(fake.url());
            const { socket } = await fake.accept();
            socket.sendJson(cycle("top", 7, "fail", outputs));
            socket.sendBinary(
                encodeImage(
                    { station: "top", seq: 7, ...size, source_width: 800, source_height: 600 },
                    washer.render(800, 600),
                ),
            );
            const capture = async (name: string, canvas: Locator) => {
                await checkWasher(canvas);
                await page.screenshot({
                    path: info.outputPath("contours-" + name + "-" + viewport.width + ".png"),
                    animations: "disabled",
                });
            };
            await capture("live", page.getByTestId("preview"));
            fake.setRunState("stopped");
            await expect(page.getByTestId("run-state")).toHaveText("已停止");
            await page.getByRole("button", { name: "流程", exact: true }).click();
            await page.getByTestId("flow-edit").click();
            await page.getByTestId("flow-try-toggle").click();
            await page.getByTestId("try-run").click();
            await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "1");
            await capture("try", page.getByTestId("try-image"));
            await page.getByRole("button", { name: "记录", exact: true }).click();
            await page.locator("[data-record]").first().click();
            await capture("records", page.getByTestId("try-image"));
        } finally {
            await fake.dispose();
        }
    });
}
