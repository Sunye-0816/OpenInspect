// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 试跑面板：列出留着的帧和样图（缩略图），选一张；开始、停止运行以后重新列，帧没了说明原因；上传样图（选文件、
// 拖进来），空文件不传，认不出的说明原因，传好的选上，拖到面板外面不打开文件；删样图。用假服务。

import { expect, type Locator, type Page, test } from "@playwright/test";
import type { FrameInfo, OperatorInfo, SampleInfo } from "../../src/api/types";
import { FakeStation, flowFile, gradient } from "./fakeStation";
import { watchPolicyViolations } from "./pages";

const OPERATORS: OperatorInfo[] = [
    {
        name: "locate.shape_match",
        label: "形状匹配",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "locate.shape_match for UI tests",
        side_effects: false,
        inputs: [{ name: "image", type: "Image", label: "图像" }],
        outputs: [{ name: "pose", type: "Pose2D", label: "位姿" }],
        params: [],
    },
];

const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [{ id: "locate", op: "locate.shape_match", inputs: { image: "input.image" } }],
};

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await FakeStation.start(["top"]);
    fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
    fake.flows.set("top", flowFile("top", FLOW));
    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
    fake.setRunState("stopped");
});

test.afterEach(async () => {
    await fake.dispose();
});

function time(second: number): string {
    return `2026-12-11T09:00:${String(second).padStart(2, "0")}.000+08:00`;
}

// 工位留着的帧（从新到旧），换掉原来的。
function keepFrames(...frames: { seq: number; second: number; width: number; height: number }[]) {
    fake.frames.set(
        "top",
        frames.map((f) => {
            const info: FrameInfo = {
                seq: f.seq,
                frame_id: f.seq + 100,
                time: time(f.second),
                width: f.width,
                height: f.height,
                channels: 1,
                depth: "u8",
            };
            return { info, image: gradient(f.width, f.height) };
        }),
    );
}

function sample(id: number, name: string, width: number, height: number) {
    const info: SampleInfo = {
        id,
        name,
        width,
        height,
        channels: 1,
        depth: "u8",
        uploaded_by: "eng",
        time: time(0),
    };
    return { info, image: gradient(width, height) };
}

async function openTry(page: Page) {
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(
        "正在改：这个流程锁在你手里，别人这时不能改。",
    );
    const toggle = page.getByTestId("flow-try-toggle");
    await toggle.click();
    await expect(toggle).toHaveAttribute("aria-pressed", "true");
    await expect(page.getByTestId("try-panel")).toBeVisible();
}

function choices(page: Page): Locator {
    return page.getByTestId("try-panel").locator(".try-choice");
}

function choice(page: Page, title: string): Locator {
    return page.getByTestId("try-panel").getByRole("button", { name: title, exact: true });
}

// 开始运行，换掉留着的帧，再停止：等界面看到了运行中再停，面板停止时重新列。
async function runAgain(page: Page, keep: () => void) {
    const note = page.getByTestId("flow-run-note");
    fake.setRunState("running");
    await expect(note).toBeVisible();
    keep();
    fake.setRunState("stopped");
    await expect(note).toHaveCount(0);
}

test("列出留着的帧和样图，先选最新的一帧；点一张换图；开始、停止运行以后重新列；帧没了说明原因", async ({
    page,
}) => {
    const violations = watchPolicyViolations(page);
    keepFrames(
        { seq: 3, second: 3, width: 800, height: 600 },
        { seq: 2, second: 2, width: 640, height: 480 },
    );
    fake.samples.push(sample(9, "样图甲.png", 300, 200));
    await openTry(page);
    const view = page.getByTestId("try-image");

    await expect(choices(page)).toHaveText(["第 3 件", "第 2 件", "样图甲.png"]);
    await expect(choice(page, "第 3 件")).toHaveAttribute("aria-pressed", "true");
    await expect(view).toHaveJSProperty("width", 800);
    // 缩略图按长边不超过 160 取（服务按整数倍缩小）。
    await expect(choice(page, "第 3 件").locator("canvas")).toHaveJSProperty("width", 160);
    await expect(choice(page, "样图甲.png").locator("canvas")).toHaveJSProperty("width", 150);
    expect(fake.imageReads).toContain("frame top 3 1024");

    await choice(page, "样图甲.png").click();
    await expect(choice(page, "样图甲.png")).toHaveAttribute("aria-pressed", "true");
    await expect(choice(page, "第 3 件")).toHaveAttribute("aria-pressed", "false");
    await expect(view).toHaveJSProperty("width", 300);

    // 又运行了一次：留着的帧换了，检测序号又从 1 开始。选的第 3 件没了，选最新的一帧。
    await choice(page, "第 3 件").click();
    await expect(view).toHaveJSProperty("width", 800);
    await runAgain(page, () =>
        keepFrames(
            { seq: 3, second: 12, width: 1000, height: 500 },
            { seq: 2, second: 11, width: 500, height: 400 },
        ),
    );
    await expect(choices(page)).toHaveText(["第 3 件", "第 2 件", "样图甲.png"]);
    await expect(choice(page, "第 3 件")).toHaveAttribute("aria-pressed", "true");
    // 同样叫第 3 件，是新的一帧：大图、缩略图都重新取。
    await expect(view).toHaveJSProperty("width", 1000);
    await expect(choice(page, "第 3 件").locator("canvas")).toHaveJSProperty("width", 143);

    // 列出来以后帧没了：说明原因，重新列。
    keepFrames({ seq: 3, second: 12, width: 1000, height: 500 });
    await choice(page, "第 2 件").click();
    await expect(page.getByTestId("try-notice")).toHaveText(
        "这一帧已经不在了（开始运行以后留着的帧会换掉），换一帧或者一张样图。",
    );
    await expect(choices(page)).toHaveText(["第 3 件", "样图甲.png"]);
    await expect(choice(page, "第 3 件")).toHaveAttribute("aria-pressed", "true");

    await page.getByTestId("flow-try-toggle").click();
    await expect(page.getByTestId("try-panel")).toHaveCount(0);
    expect(violations).toEqual([]);
});

test("上传样图：选文件、拖进来；空文件不传，认不出的说明原因；传好的选上；能删", async ({
    page,
}) => {
    await openTry(page);
    await expect(page.getByTestId("try-empty")).toBeVisible();
    const input = page.getByTestId("try-file");
    const notice = page.getByTestId("try-notice");
    const view = page.getByTestId("try-image");

    await input.setInputFiles({
        name: "零件.png",
        mimeType: "image/png",
        buffer: Buffer.from([1, 2, 3]),
    });
    await expect(choice(page, "零件.png")).toHaveAttribute("aria-pressed", "true");
    expect(fake.uploads).toEqual([{ name: "零件.png", bytes: 3 }]);
    await expect(view).toHaveJSProperty("width", 640);

    await input.setInputFiles({ name: "空.png", mimeType: "image/png", buffer: Buffer.alloc(0) });
    await expect(notice).toHaveText("空.png 是空文件");
    expect(fake.uploads).toHaveLength(1);

    fake.uploadReplies.push({
        status: 400,
        body: { error: { code: "InvalidArgument", reason: "bad_image", message: "cannot decode" } },
    });
    await input.setInputFiles({ name: "坏.png", mimeType: "image/png", buffer: Buffer.from([9]) });
    await expect(notice).toHaveText(
        "认不出 坏.png：要是 PNG、JPEG、BMP、PGM 或 PPM 图片，也可能文件坏了。",
    );
    await expect(choices(page)).toHaveText(["零件.png"]);

    // 把文件拖到面板上。
    fake.uploadImage = gradient(320, 240);
    const panel = page.getByTestId("try-panel");
    const dataTransfer = await page.evaluateHandle(() => {
        const dt = new DataTransfer();
        dt.items.add(
            new File([new Uint8Array([1, 2, 3, 4])], "拖进来的.png", { type: "image/png" }),
        );
        return dt;
    });
    await panel.dispatchEvent("dragover", { dataTransfer });
    await expect(panel.locator(".try-drop")).toHaveText("松开鼠标，把图片传成样图");
    await panel.dispatchEvent("drop", { dataTransfer });
    await expect(panel.locator(".try-drop")).toHaveCount(0);
    await expect(choice(page, "拖进来的.png")).toHaveAttribute("aria-pressed", "true");
    await expect(notice).toHaveCount(0);
    expect(fake.uploads.at(-1)).toEqual({ name: "拖进来的.png", bytes: 4 });
    await expect(view).toHaveJSProperty("width", 320);
    await expect(choices(page)).toHaveText(["拖进来的.png", "零件.png"]);

    // 拖到面板外面松开：挡掉浏览器打开文件的默认动作，不上传。
    const outside = await page.getByTestId("flow-canvas").evaluate((el) => {
        const dt = new DataTransfer();
        dt.items.add(new File([new Uint8Array([1])], "外面.png", { type: "image/png" }));
        const init = { dataTransfer: dt, bubbles: true, cancelable: true };
        const over = new DragEvent("dragover", init);
        el.dispatchEvent(over);
        const effect = dt.dropEffect;
        const drop = new DragEvent("drop", init);
        el.dispatchEvent(drop);
        return { over: over.defaultPrevented, effect, drop: drop.defaultPrevented };
    });
    expect(outside).toEqual({ over: true, effect: "none", drop: true });
    expect(fake.uploads).toHaveLength(3);

    // 删掉选着的那张，选剩下的。
    await page.getByRole("button", { name: "删掉样图 拖进来的.png" }).click();
    await expect(choices(page)).toHaveText(["零件.png"]);
    await expect(choice(page, "零件.png")).toHaveAttribute("aria-pressed", "true");
    await expect(view).toHaveJSProperty("width", 640);
    expect(fake.samples.map((s) => s.info.name)).toEqual(["零件.png"]);
});
