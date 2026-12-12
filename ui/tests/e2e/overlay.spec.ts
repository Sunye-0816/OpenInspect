// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 结果叠加、断线重连、关闭码 4401：用假的检测服务（fakeStation.ts）喂固定的消息，在画布上已知的位置取像素。

import { expect, type Page, test } from "@playwright/test";
import type { OutputValue } from "../../src/live/messages";
import { cycle, encodeImage, FakeStation } from "./fakeStation";

// 预览图 400×300，原图 800×600：从像素中心坐标换到边界坐标，再按宽高比缩放到画布上。
const PREVIEW = {
    width: 400,
    height: 300,
    channels: 1 as const,
    source_width: 800,
    source_height: 600,
};

function preview(station: string, seq: number, gray = 0): Buffer {
    const pixels = new Uint8Array(PREVIEW.width * PREVIEW.height).fill(gray);
    return encodeImage({ station, seq, ...PREVIEW }, pixels);
}

const COLORS = {
    pose: [0x22, 0xd3, 0xee],
    detection: [0xfa, 0xcc, 0x15],
    region: [0x60, 0xa5, 0xfa],
    fit: [0xf4, 0x72, 0xb6],
} as const;

// 原图坐标 (x, y) 处、再挪 (dx, dy) 个屏幕像素的地方，周围 5×5 个画布像素。和 drawPreview 一样算位置。
function pixelsAt(page: Page, station: string, x: number, y: number, dx = 0, dy = 0) {
    const args = { x, y, dx, dy, ...PREVIEW };
    return page
        .getByTestId(`station-${station}`)
        .getByTestId("preview")
        .evaluate((canvas: HTMLCanvasElement, a) => {
            const scale = Math.min(canvas.width / a.width, canvas.height / a.height);
            const w = Math.round(a.width * scale);
            const h = Math.round(a.height * scale);
            const ratio = canvas.width / canvas.clientWidth;
            const cx =
                Math.floor((canvas.width - w) / 2) +
                ((a.x + 0.5) * w) / a.source_width +
                a.dx * ratio;
            const cy =
                Math.floor((canvas.height - h) / 2) +
                ((a.y + 0.5) * h) / a.source_height +
                a.dy * ratio;
            const data = canvas
                .getContext("2d")
                ?.getImageData(Math.round(cx) - 2, Math.round(cy) - 2, 5, 5).data;
            const out: number[][] = [];
            for (let i = 0; data !== undefined && i < data.length; i += 4) {
                out.push([data[i] ?? 0, data[i + 1] ?? 0, data[i + 2] ?? 0]);
            }
            return out;
        }, args);
}

// 这一小块里离 color 最近的像素，每个通道差多少（取差得最多的那个通道）。
async function distance(
    page: Page,
    color: readonly number[],
    station: string,
    x: number,
    y: number,
    dx = 0,
    dy = 0,
): Promise<number> {
    const pixels = await pixelsAt(page, station, x, y, dx, dy);
    return Math.min(
        ...pixels.map((p) => Math.max(...p.map((v, i) => Math.abs(v - (color[i] ?? 0))))),
    );
}

// 这一小块里最亮的通道值：黑图上什么都没画的地方整块都应该接近 0。
async function brightest(
    page: Page,
    station: string,
    x: number,
    y: number,
    dx = 0,
    dy = 0,
): Promise<number> {
    const pixels = await pixelsAt(page, station, x, y, dx, dy);
    return Math.max(...pixels.flat());
}

// 第 1 件：每种几何输出各一个（再加一个不画的掩膜）。第 2 件只有一个换了位置的 Pose2D。
const FIRST: Record<string, OutputValue> = {
    "locate.pose": {
        type: "Pose2D",
        value: { x_px: 400, y_px: 300, angle_deg: 90, scale: 1, score: 0.9 },
    },
    "detect.boxes": {
        type: "std::vector<Detection>",
        value: [
            {
                class_id: 1,
                class_name: "scratch",
                confidence: 0.91,
                box: { kind: "rect", cx: 200, cy: 150, width: 100, height: 60, angle_deg: 0 },
                mask: null,
            },
        ],
    },
    "roi.box": {
        type: "Region",
        value: { kind: "rotated_rect", cx: 600, cy: 150, width: 160, height: 80, angle_deg: 30 },
    },
    "roi.polygon": {
        type: "Region",
        value: {
            kind: "polygon",
            points: [
                { x: 100, y: 400 },
                { x: 300, y: 400 },
                { x: 200, y: 550 },
            ],
        },
    },
    "seg.mask": { type: "Region", value: { kind: "mask", mask: { width: 800, height: 600 } } },
    "fit.lines": {
        type: "std::vector<Line2D>",
        value: [{ p1_px: { x: 450, y: 450 }, p2_px: { x: 750, y: 450 }, rms: 0.1, score: 1 }],
    },
    "fit.circles": {
        type: "std::vector<Circle2D>",
        value: [{ center_px: { x: 650, y: 530 }, radius_px: 50, rms: 0.2, score: 1 }],
    },
};
const SECOND: Record<string, OutputValue> = {
    "locate.pose": {
        type: "Pose2D",
        value: { x_px: 100, y_px: 100, angle_deg: 0, scale: 1, score: 0.9 },
    },
};

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await FakeStation.start(["top"]);
});

test.afterEach(async () => {
    await fake.dispose();
});

test("按同一 seq 的结果画叠加：十字和方向、框、旋转矩形、多边形、线段、圆", async ({ page }) => {
    await page.goto(fake.url());
    const { socket } = await fake.accept();
    socket.sendJson(cycle("top", 1, "fail", FIRST));
    socket.sendJson(cycle("top", 2, "pass", SECOND));
    socket.sendBinary(preview("top", 1)); // 第 2 件的结果先到了，图还是第 1 件的
    const canvas = page.getByTestId("station-top").getByTestId("preview");
    await expect(canvas).toHaveAttribute("data-seq", "1");

    const near = 60; // 抗锯齿以后颜色差多少还算画上了
    // Pose2D：角度 90° 朝上（图像上看逆时针为正），朝向那边的线长，背面和两侧短。
    expect(await distance(page, COLORS.pose, "top", 400, 300)).toBeLessThan(near);
    expect(await distance(page, COLORS.pose, "top", 400, 300, 0, -18)).toBeLessThan(near);
    expect(await brightest(page, "top", 400, 300, 0, 18)).toBeLessThan(20);
    expect(await brightest(page, "top", 400, 300, 18, 0)).toBeLessThan(20);
    // Detection 的框（类别和置信度写在上边）。
    expect(await distance(page, COLORS.detection, "top", 200, 180)).toBeLessThan(near);
    expect(await distance(page, COLORS.detection, "top", 150, 150)).toBeLessThan(near);
    // 旋转矩形：转了 30°，长边中点在 (620, 184.6)，短边中点在 (669.3, 110)；
    // 不转时的左上角 (520, 110) 离转过的框 30 多个像素，什么都没有。
    expect(await distance(page, COLORS.region, "top", 620, 184.6)).toBeLessThan(near);
    expect(await distance(page, COLORS.region, "top", 669.3, 110)).toBeLessThan(near);
    expect(await brightest(page, "top", 520, 110)).toBeLessThan(20);
    // 多边形、线段、圆（圆心不画）。
    expect(await distance(page, COLORS.region, "top", 200, 400)).toBeLessThan(near);
    expect(await distance(page, COLORS.fit, "top", 600, 450)).toBeLessThan(near);
    expect(await distance(page, COLORS.fit, "top", 700, 530)).toBeLessThan(near);
    expect(await brightest(page, "top", 650, 530)).toBeLessThan(20);
    expect(await brightest(page, "top", 50, 50)).toBeLessThan(20);

    // 第 2 件的图：只有它自己的十字，第 1 件的框不在了。
    socket.sendBinary(preview("top", 2));
    await expect(canvas).toHaveAttribute("data-seq", "2");
    expect(await distance(page, COLORS.pose, "top", 100, 100)).toBeLessThan(near);
    expect(await brightest(page, "top", 200, 180)).toBeLessThan(20);
    expect(await brightest(page, "top", 400, 300)).toBeLessThan(20);
});

test("线宽按屏幕像素固定，不随图缩放", async ({ page }) => {
    await page.goto(fake.url());
    const { socket } = await fake.accept();
    socket.sendJson(cycle("top", 1, "pass", FIRST));
    socket.sendBinary(preview("top", 1));
    const canvas = page.getByTestId("station-top").getByTestId("preview");
    await expect(canvas).toHaveAttribute("data-seq", "1");
    // 线段在 y = 450 上：往下 4 个屏幕像素已经是黑的（线宽 2 像素，深色的边再宽 1 像素）。
    for (const size of [
        { width: 1280, height: 720 },
        { width: 640, height: 480 },
    ]) {
        await page.setViewportSize(size);
        await expect.poll(() => distance(page, COLORS.fit, "top", 600, 450)).toBeLessThan(60);
        expect(await brightest(page, "top", 600, 450, 0, 5)).toBeLessThan(20);
    }
});

test("断线：整页提示、画面不清空；服务回来以后自动重连", async ({ page }) => {
    await page.goto(fake.url());
    const first = await fake.accept();
    first.socket.sendJson(cycle("top", 1, "pass"));
    first.socket.sendBinary(preview("top", 1, 128));
    const tile = page.getByTestId("station-top");
    await expect(tile.getByTestId("preview")).toHaveAttribute("data-seq", "1");

    first.socket.close(1001);
    await expect(page.getByTestId("disconnected")).toHaveText("和检测服务断开，正在重连");
    await expect(page.getByTestId("connection")).toHaveText("已断开，正在重连");
    await expect(tile.getByTestId("verdict")).toHaveText("OK");
    expect(await distance(page, [128, 128, 128], "top", 50, 50)).toBeLessThan(4);

    const second = await fake.accept(); // 1 秒后重连
    expect(second.hello.token).toBeNull();
    await expect(page.getByTestId("disconnected")).toHaveCount(0);
    await expect(page.getByTestId("connection")).toHaveText("已连接");
});

test("关闭码 4401：提示重新登录，清掉令牌，按本机操作工重连", async ({ page }) => {
    fake.tokens.set("tok-1", { user: "eng", role: "engineer" });
    await page.addInitScript(() => {
        if (sessionStorage.getItem("openinspect.started") === null) {
            sessionStorage.setItem("openinspect.started", "1");
            sessionStorage.setItem("openinspect.token", "tok-1");
        }
    });
    await page.goto(fake.url());
    const first = await fake.accept();
    expect(first.hello.token).toBe("tok-1");
    await expect(page.getByTestId("user")).toHaveText("eng · 工程师");

    fake.tokens.delete("tok-1"); // 服务重启过，令牌不认识了
    first.socket.close(4401);
    await expect(page.getByTestId("notice")).toContainText("请重新登录");
    const second = await fake.accept();
    expect(second.hello.token).toBeNull();
    await expect(page.getByTestId("user")).toHaveText("本机（未登录） · 操作工");
    await expect(page.getByTestId("connection")).toHaveText("已连接");
    expect(await page.evaluate(() => sessionStorage.getItem("openinspect.token"))).toBeNull();
});
