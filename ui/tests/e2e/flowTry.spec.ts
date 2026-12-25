// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 试跑面板：列出留着的帧和样图（缩略图），选一张；开始、停止运行以后重新列，帧没了说明原因；上传样图（选文件、
// 拖进来），空文件不传，认不出的说明原因，传好的选上，拖到面板外面不打开文件；删样图。试跑：发出去的流程去掉
// ui，结果和出错的说明，重新加载；改了就试跑：停手半秒再跑，挪节点不跑，跑着又改了跑完再跑最新的，运行中不跑。
// 结果写在节点下面（出错的标红，没跑到、跳过的变灰），选中节点看全部输出；画在图上，能按节点开关；铺满窗口
// 放大看（取原图、按光标缩放、拖动，拖到上面的文件不传）。用假服务。

import { expect, type Locator, type Page, test } from "@playwright/test";
import type {
    FrameInfo,
    OperatorInfo,
    PortInfo,
    SampleInfo,
    TryNodeResult,
} from "../../src/api/types";
import { type FakeImage, FakeStation, flowFile, gradient, tryResult } from "./fakeStation";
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
        params: [
            {
                name: "min_score",
                label: "最低分",
                description: "min_score for UI tests",
                type: "double",
                default: 0.5,
                min: 0,
                max: 1,
                unit: "",
                choices: [],
                advanced: false,
            },
        ],
    },
];

function operator(
    name: string,
    label: string,
    inputs: PortInfo[],
    outputs: PortInfo[],
    sideEffects = false,
): OperatorInfo {
    return {
        name,
        label,
        version: "1.0.0",
        license: "Apache-2.0",
        summary: `${name} for UI tests`,
        side_effects: sideEffects,
        inputs,
        outputs,
        params: [],
    };
}

OPERATORS.push(
    operator(
        "measure.caliper",
        "卡尺测量",
        [
            { name: "image", type: "Image", label: "图像" },
            { name: "pose", type: "Pose2D", label: "参考位姿" },
        ],
        [{ name: "measurements", type: "std::vector<Measurement>", label: "测量值" }],
    ),
    operator(
        "io.modbus_tcp",
        "Modbus TCP 输出",
        [{ name: "values", type: "std::vector<Measurement>", label: "测量值" }],
        [],
        true,
    ),
);

const RUNNING = "正在运行：停止运行以后才能保存、试跑（试跑会和产线抢 CPU、显卡），可以先改着。";

const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [{ id: "locate", op: "locate.shape_match", inputs: { image: "input.image" } }],
};

// 定位、卡尺测量、写 PLC（对外输出，试跑时跳过）。
const LINE_FLOW = {
    ...FLOW,
    nodes: [
        ...FLOW.nodes,
        {
            id: "caliper",
            op: "measure.caliper",
            inputs: { image: "input.image", pose: "locate.pose" },
        },
        { id: "plc", op: "io.modbus_tcp", inputs: { values: "caliper.measurements" } },
    ],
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

// 工位留着的帧（从新到旧），换掉原来的。没给图的是灰度渐变图。
function keepFrames(
    ...frames: { seq: number; second: number; width: number; height: number; image?: FakeImage }[]
) {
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
            return { info, image: f.image ?? gradient(f.width, f.height) };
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
    const { socket } = await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(
        "正在改：这个流程锁在你手里，别人这时不能改。",
    );
    const toggle = page.getByTestId("flow-try-toggle");
    await toggle.click();
    await expect(toggle).toHaveAttribute("aria-pressed", "true");
    await expect(page.getByTestId("try-panel")).toBeVisible();
    return socket;
}

function choices(page: Page): Locator {
    return page.getByTestId("try-panel").locator(".try-choice");
}

function choice(page: Page, title: string): Locator {
    return page.getByTestId("try-panel").getByRole("button", { name: title, exact: true });
}

function node(page: Page, id: string): Locator {
    return page.getByTestId(`rf__node-${id}`);
}

// 开关试跑面板时画布重新挂载、适应窗口：等节点不再动。
async function settled(page: Page) {
    await expect(node(page, "locate")).toBeVisible();
    let last = "";
    await expect(async () => {
        const now = JSON.stringify(await node(page, "locate").boundingBox());
        const same = now === last;
        last = now;
        expect(same).toBe(true);
    }).toPass({ intervals: [100] });
}

async function setMinScore(page: Page, value: string) {
    await node(page, "locate").locator(".flow-node-head").click();
    const input = page.getByTestId("param-panel").locator('[data-param="min_score"] input');
    await input.fill(value);
    await input.press("Enter");
}

// 拖动节点（移动超过 1 像素才开始拖）。
async function moveNode(page: Page, id: string) {
    const box = await node(page, id).locator(".flow-node-head").boundingBox();
    if (box === null) throw new Error("not visible");
    const x = box.x + box.width / 2;
    const y = box.y + box.height / 2;
    await page.mouse.move(x, y);
    await page.mouse.down();
    await page.mouse.move(x + 2, y);
    await page.mouse.move(x + 42, y + 30, { steps: 5 });
    await page.mouse.up();
}

type Json = Record<string, unknown>;

function sentNodes(i: number): Json[] {
    const content = fake.tryRequests[i]?.body.content as { nodes: Json[] };
    return content.nodes;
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
    await expect(view).toHaveAttribute("data-image", "800x600");
    // 缩略图按长边不超过 160 取（服务按整数倍缩小）。
    await expect(choice(page, "第 3 件").locator("canvas")).toHaveJSProperty("width", 160);
    await expect(choice(page, "样图甲.png").locator("canvas")).toHaveJSProperty("width", 150);
    expect(fake.imageReads).toContain("frame top 3 1024");

    await choice(page, "样图甲.png").click();
    await expect(choice(page, "样图甲.png")).toHaveAttribute("aria-pressed", "true");
    await expect(choice(page, "第 3 件")).toHaveAttribute("aria-pressed", "false");
    await expect(view).toHaveAttribute("data-image", "300x200");

    // 又运行了一次：留着的帧换了，检测序号又从 1 开始。选的第 3 件没了，选最新的一帧。
    await choice(page, "第 3 件").click();
    await expect(view).toHaveAttribute("data-image", "800x600");
    await runAgain(page, () =>
        keepFrames(
            { seq: 3, second: 12, width: 1000, height: 500 },
            { seq: 2, second: 11, width: 500, height: 400 },
        ),
    );
    await expect(choices(page)).toHaveText(["第 3 件", "第 2 件", "样图甲.png"]);
    await expect(choice(page, "第 3 件")).toHaveAttribute("aria-pressed", "true");
    // 同样叫第 3 件，是新的一帧：大图、缩略图都重新取。
    await expect(view).toHaveAttribute("data-image", "1000x500");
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
    await expect(view).toHaveAttribute("data-image", "640x480");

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
    await expect(view).toHaveAttribute("data-image", "320x240");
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
    await expect(view).toHaveAttribute("data-image", "640x480");
    expect(fake.samples.map((s) => s.info.name)).toEqual(["零件.png"]);
});

test("试跑：发出去的流程去掉 ui；说明结果和出错，加载出错点按钮选中节点；改了说明是改之前的结果；能重新加载；运行中变灰", async ({
    page,
}) => {
    keepFrames({ seq: 3, second: 3, width: 800, height: 600 });
    await openTry(page);
    await settled(page);
    const run = page.getByTestId("try-run");
    const status = page.getByTestId("try-status");

    await run.click();
    await expect(status).toHaveText("跑完了：流程跑了 1.5 ms，加载流程用了 12.5 ms。");
    expect(fake.tryRequests).toHaveLength(1);
    const first = fake.tryRequests[0]?.body;
    expect(first?.image).toEqual({ frame: 3 });
    // 位置写在 ui 里（开始改时已经写进内容），发出去的去掉了。
    expect(JSON.stringify(first?.content)).not.toContain('"ui"');
    expect(sentNodes(0)).toEqual([
        { id: "locate", op: "locate.shape_match", inputs: { image: "input.image" } },
    ]);

    // 挪节点不算改了流程；改参数算。
    await moveNode(page, "locate");
    await expect(page.getByTestId("flow-undo")).toBeEnabled();
    await expect(status).toHaveText("跑完了：流程跑了 1.5 ms，加载流程用了 12.5 ms。");
    await setMinScore(page, "0.8");
    await expect(status).toContainText("流程改过了，这是改之前的结果。");
    await run.click();
    await expect(status).toHaveText("跑完了：流程跑了 1.5 ms，加载流程用了 12.5 ms。");
    expect(sentNodes(1)[0]?.params).toEqual({ min_score: 0.8 });

    // 服务用的是留着的流程：能重新加载再跑。
    fake.tryReply = (_station, body) => ({
        status: 200,
        body: { ...tryResult(body, { width: 800, height: 600, channels: 1 }), reused: true },
    });
    await run.click();
    await expect(status).toHaveText(
        "跑完了：流程跑了 1.5 ms，用的是上次加载好的流程（模板图、模型换过了就 重新加载再跑）。",
    );
    await page.getByTestId("try-reload").click();
    await expect.poll(() => fake.tryRequests.length).toBe(4);
    expect(fake.tryRequests[3]?.body.reload).toBe(true);
    expect(fake.tryRequests[2]?.body.reload).toBeUndefined();

    // 跑的时候节点出错（照样 200）：说明，点节点 ID 选中它。
    fake.tryReply = (_station, body) => ({
        status: 200,
        body: {
            ...tryResult(body, { width: 800, height: 600, channels: 1 }),
            error: { code: "NotFound", message: "no shape found", node: "locate" },
        },
    });
    await page.getByTestId("flow-canvas").click({ position: { x: 5, y: 5 } });
    await expect(page.getByTestId("param-panel").getByLabel("节点 ID")).toHaveCount(0);
    await run.click();
    const failed = page.getByTestId("try-failed");
    await expect(failed).toHaveText("节点 locate 出错：no shape found");
    await failed.getByRole("button", { name: "locate" }).click();
    await expect(page.getByTestId("param-panel").getByLabel("节点 ID")).toHaveValue("locate");

    // 加载不了（400 带 node）：说明，点“试跑”跑的直接选中那个节点。
    fake.tryReply = () => ({
        status: 400,
        body: {
            error: {
                code: "InvalidArgument",
                reason: "",
                message: 'node "locate": min_score out of range',
                node: "locate",
            },
        },
    });
    await page.getByTestId("flow-canvas").click({ position: { x: 5, y: 5 } });
    await run.click();
    const error = page.getByTestId("try-error");
    await expect(error.locator("p")).toHaveText(
        "节点 locate 有问题，服务加载不了这个流程。 选中它",
    );
    await expect(error.locator("code")).toHaveText('node "locate": min_score out of range');
    await expect(failed).toHaveCount(0);
    await expect(page.getByTestId("param-panel").getByLabel("节点 ID")).toHaveValue("locate");

    // 运行中：“试跑”是灰的，说明原因。
    fake.setRunState("running");
    await expect(run).toBeDisabled();
    await expect(run).toHaveAttribute("title", RUNNING);
    await expect(page.getByTestId("flow-run-note")).toHaveText(RUNNING);
    fake.setRunState("stopped");
    await expect(run).toBeEnabled();
});

test("改了就试跑：打开就跑；改参数停手半秒再跑，挪节点不跑；跑着又改了，跑完再跑最新的；运行中不跑，停止以后跑", async ({
    page,
}) => {
    keepFrames({ seq: 3, second: 3, width: 800, height: 600 });
    await openTry(page);
    await settled(page);
    const status = page.getByTestId("try-status");

    await page.getByTestId("try-auto").check();
    await expect.poll(() => fake.tryRequests.length).toBe(1);
    await expect(status).toHaveText("跑完了：流程跑了 1.5 ms，加载流程用了 12.5 ms。");

    await setMinScore(page, "0.6");
    await expect.poll(() => fake.tryRequests.length).toBe(2);
    expect(sentNodes(1)[0]?.params).toEqual({ min_score: 0.6 });

    await moveNode(page, "locate");
    await expect(page.getByTestId("flow-undo")).toBeEnabled();
    await page.waitForTimeout(1000);
    expect(fake.tryRequests).toHaveLength(2);

    // 跑得慢：跑着的时候又改了，这次的结果不用，跑完马上跑最新的；同一时间只发一个请求。
    fake.tryDelayMs = 1500;
    await setMinScore(page, "0.7");
    await expect.poll(() => fake.tryRequests.length).toBe(3);
    await expect(status).toHaveText("正在试跑…");
    await expect(page.getByTestId("try-run")).toBeDisabled();
    await setMinScore(page, "0.9");
    await expect.poll(() => fake.tryRequests.length, { timeout: 5000 }).toBe(4);
    expect(sentNodes(3)[0]?.params).toEqual({ min_score: 0.9 });
    await expect(status).toHaveText("正在试跑…");
    await expect(status).toHaveText("跑完了：流程跑了 1.5 ms，加载流程用了 12.5 ms。");
    expect(fake.tryRequests).toHaveLength(4);
    expect(fake.tryMostAtOnce).toBe(1);
    fake.tryDelayMs = 0;

    // 运行中不跑；停止以后跑最新的。
    fake.setRunState("running");
    await expect(page.getByTestId("flow-run-note")).toBeVisible();
    await setMinScore(page, "0.4");
    await page.waitForTimeout(1000);
    expect(fake.tryRequests).toHaveLength(4);
    fake.setRunState("stopped");
    await expect.poll(() => fake.tryRequests.length).toBe(5);
    expect(sentNodes(4)[0]?.params).toEqual({ min_score: 0.4 });
});

// 在服务已经处理完、浏览器还没收到回复时操作面板。放行后等浏览器处理完这次回复再断言。
async function holdTry(page: Page) {
    let release!: () => void;
    const gate = new Promise<void>((resolve) => (release = resolve));
    const url = "**/flow/try";
    await page.route(
        url,
        async (route) => {
            const response = await route.fetch();
            await gate;
            await route.fulfill({ response });
        },
        { times: 1 },
    );
    return async () => {
        const response = page.waitForResponse(url);
        release();
        await (await response).finished();
        await page.evaluate(
            () =>
                new Promise<void>((resolve) =>
                    requestAnimationFrame(() => requestAnimationFrame(() => resolve())),
                ),
        );
    };
}

test("关掉试跑面板再打开，迟到的旧结果不能写回画布", async ({ page }) => {
    keepFrames({ seq: 3, second: 3, width: 800, height: 600 });
    await openTry(page);
    const release = await holdTry(page);
    await page.getByTestId("try-run").click();
    await expect.poll(() => fake.tryRequests.length).toBe(1);
    const toggle = page.getByTestId("flow-try-toggle");
    await toggle.click();
    await toggle.click();
    await expect(page.getByTestId("try-run")).toBeEnabled();
    await release();
    const result = page.getByTestId("try-result-locate");
    await expect(result).toHaveCount(0);
    await page.getByTestId("try-run").click();
    await expect(result).toBeVisible();
});

test("试跑中换图：旧图报错也不能选节点或提示新图出错", async ({ page }) => {
    keepFrames({ seq: 3, second: 3, width: 800, height: 600 });
    fake.samples.push(sample(9, "样图甲.png", 300, 200));
    fake.tryReply = () => ({
        status: 400,
        body: {
            error: { code: "InvalidArgument", reason: "", message: "bad node", node: "locate" },
        },
    });
    await openTry(page);
    const release = await holdTry(page);
    await page.getByTestId("try-run").click();
    await expect.poll(() => fake.tryRequests.length).toBe(1);
    await choice(page, "样图甲.png").click();
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-image", "300x200");
    await release();
    await expect(page.getByTestId("try-run")).toBeEnabled();
    await expect(page.getByTestId("try-error")).toHaveCount(0);
    await expect(page.getByTestId("param-panel").getByLabel("节点 ID")).toHaveCount(0);
});

test("关闭自动试跑时取消已排队的下一次请求", async ({ page }) => {
    keepFrames({ seq: 3, second: 3, width: 800, height: 600 });
    await openTry(page);
    const release = await holdTry(page);
    await page.getByTestId("try-auto").check();
    await expect.poll(() => fake.tryRequests.length).toBe(1);
    await setMinScore(page, "0.7");
    // 越过自动试跑的 500 ms，第二次请求正在等第一份回复。
    await page.waitForTimeout(650);
    await page.getByTestId("try-auto").uncheck();
    await release();
    await expect(page.getByTestId("try-run")).toBeEnabled();
    expect(fake.tryRequests).toHaveLength(1);
    await expect(page.getByTestId("try-result-locate")).toHaveCount(0);
});

test("试跑结果写在节点下面：耗时和输出简要，出错的标红，没跑到、跳过的变灰；选中节点看全部输出；关了面板就不写；窗口不宽时收起算子列表", async ({
    page,
}) => {
    fake.flows.set("top", flowFile("top", LINE_FLOW));
    keepFrames({ seq: 3, second: 3, width: 800, height: 600 });
    const image = { width: 800, height: 600, channels: 1 };
    const pose = {
        type: "Pose2D",
        value: { x_px: 400.5, y_px: 300.25, angle_deg: 1.5, scale: 1, score: 0.97 },
    };
    const widths = {
        type: "std::vector<Measurement>",
        value: [
            { name: "宽", value: 12.034, unit: "mm", lower: 11.9, upper: 12.1, verdict: "pass" },
        ],
    };
    const reply = (change: (n: TryNodeResult) => TryNodeResult, error: unknown = null) => {
        fake.tryReply = (_station, body) => {
            const r = tryResult(body, image, {
                locate: { pose },
                caliper: { measurements: widths },
            });
            return { status: 200, body: { ...r, error, nodes: r.nodes.map(change) } };
        };
    };
    reply((n) => {
        if (n.id === "locate") return { ...n, elapsed_ms: 12.3 };
        if (n.id === "plc") return { ...n, state: "skipped", elapsed_ms: null };
        return n;
    });
    await openTry(page);
    await settled(page);
    const result = (id: string) => page.getByTestId(`try-result-${id}`);
    const card = (id: string) => node(page, id).locator(".flow-node");

    await page.getByTestId("try-run").click();
    await expect(result("locate")).toHaveText("12.3 ms · 1 个位姿");
    await expect(result("caliper")).toHaveText("1.5 ms · 宽 12.034 mm 合格");
    await expect(result("plc")).toHaveText("跳过：试跑不对外输出");
    await expect(result("plc")).toHaveAttribute("title", /不运行对外输出的节点/);
    await expect(card("plc")).toHaveClass(/try-skipped/);
    await expect(card("caliper")).toHaveClass(/try-ok/);
    await expect(result("input.image")).toHaveCount(0);

    // 选中节点：参数下面列出它的全部输出，原始数据点开看。
    await node(page, "caliper").locator(".flow-node-head").click();
    const outputs = page.getByTestId("try-outputs");
    await expect(outputs.locator(".try-state")).toHaveText("跑完了，用了 1.5 ms。");
    const port = outputs.locator('[data-port="measurements"]');
    await expect(port.locator(".try-output-label")).toHaveText("测量值");
    await expect(port.locator(".try-output-brief")).toHaveText("宽 12.034 mm 合格");
    await port.locator("summary").click();
    await expect(port.locator("pre")).toContainText('"value": 12.034');

    // 定位出错：它标红，后面的没跑到。
    reply(
        (n) => {
            if (n.id === "locate") {
                const error = { code: "NotFound", message: "no shape found" };
                return { ...n, state: "error", error, outputs: {} };
            }
            const state = n.id === "plc" ? "skipped" : "not_run";
            return { ...n, state, elapsed_ms: null, outputs: {} };
        },
        { code: "NotFound", message: "no shape found", node: "locate" },
    );
    await page.getByTestId("try-run").click();
    await expect(result("locate")).toHaveText("出错：no shape found");
    await expect(card("locate")).toHaveClass(/try-error/);
    await expect(result("caliper")).toHaveText("没跑到：前面的节点出错了");
    await expect(card("caliper")).toHaveClass(/try-not_run/);
    await expect(outputs.locator(".try-state")).toHaveText("没跑到：前面的节点出错了。");
    await expect(outputs.locator("li")).toHaveCount(0);

    // 窗口不宽时开着试跑面板收起算子列表，给画布留地方；宽的窗口不收。
    const palette = page.locator(".flow-palette");
    await expect(palette).toBeHidden();
    await page.setViewportSize({ width: 1920, height: 1080 });
    await expect(palette).toBeVisible();
    await page.setViewportSize({ width: 1280, height: 720 });
    await expect(palette).toBeHidden();

    // 关了试跑面板：节点下面、参数下面都不再写。
    await page.getByTestId("flow-try-toggle").click();
    await expect(result("locate")).toHaveCount(0);
    await expect(outputs).toHaveCount(0);
    await expect(palette).toBeVisible();
});

test("无效的参数和节点 ID 不能让试跑或保存悄悄使用旧值", async ({ page }) => {
    keepFrames({ seq: 3, second: 3, width: 800, height: 600 });
    await openTry(page);
    await settled(page);
    await setMinScore(page, "0.7");
    const panel = page.getByTestId("param-panel");
    const score = panel.locator('[data-param="min_score"] input');
    const id = panel.getByLabel("节点 ID");
    const run = page.getByTestId("try-run");
    const save = page.getByTestId("flow-save");
    await expect(save).toBeEnabled();
    await score.fill("abc");
    await score.press("Control+s");
    await expect(score).toHaveAttribute("aria-invalid", "true");
    await expect(run).toBeDisabled();
    await expect(save).toBeDisabled();
    await page.getByTestId("try-auto").check();
    await page.waitForTimeout(650);
    expect(fake.tryRequests).toHaveLength(0);
    expect(fake.flowSaves).toHaveLength(0);
    await page.getByTestId("try-auto").uncheck();
    await id.fill("1bad");
    await id.press("Enter");
    await score.press("Escape");
    await expect(save).toBeDisabled();
    await id.press("Escape");
    await expect(save).toBeEnabled();
    await score.fill("0.9");
    await run.click();
    await expect.poll(() => fake.tryRequests.length).toBe(1);
    expect(sentNodes(0)[0]?.params).toEqual({ min_score: 0.9 });
});

test("长输出可按需看完整原始数据，叠加达到上限时明确提示", async ({ page }) => {
    keepFrames({ seq: 3, second: 3, width: 800, height: 600 });
    const value = Array.from({ length: 501 }, (_, i) => ({ x_px: i, y_px: 25, angle_deg: 0 }));
    fake.tryReply = (_station, body) => ({
        status: 200,
        body: tryResult(
            body,
            { width: 800, height: 600, channels: 1 },
            {
                locate: { pose: { type: "std::vector<Pose2D>", value } },
            },
        ),
    });
    await openTry(page);
    await settled(page);
    await page.getByTestId("try-run").click();
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "500");
    await node(page, "locate").locator(".flow-node-head").click();
    const port = page.getByTestId("try-outputs").locator('[data-port="pose"]');
    await port.locator("summary").click();
    await expect(port.locator("pre")).toContainText('"x_px": 500');
    expect(JSON.parse((await port.locator("pre").textContent()) ?? "")).toEqual(value);
    const layers = page.getByTestId("try-layers");
    await expect(layers).toContainText("仅显示前 500 个图形");
    await layers.getByLabel("locate").uncheck();
    await expect(layers).not.toContainText("仅显示前 500 个图形");
});

// 全黑的图：画上去的结果好认。
function black(width: number, height: number): FakeImage {
    return { width, height, channels: 1, render: (w, h) => new Uint8Array(w * h) };
}

const POSE_COLOR = [0x22, 0xd3, 0xee] as const;

// 试跑的图上原图坐标 (x, y) 周围 5×5 个画布像素。和 drawPreview 一样算位置：图按比例缩放、居中，
// 原图坐标从像素中心起算，加半个像素再乘画出来的宽 / 原图的宽。
function overlayPixels(
    page: Page,
    source: { width: number; height: number },
    x: number,
    y: number,
) {
    const args = { x, y, sw: source.width, sh: source.height };
    return page.getByTestId("try-image").evaluate((canvas: HTMLCanvasElement, a) => {
        const [width = 0, height = 0] = (canvas.dataset.image ?? "").split("x").map(Number);
        const scale = Math.min(canvas.width / width, canvas.height / height);
        const w = Math.round(width * scale);
        const h = Math.round(height * scale);
        const cx = Math.floor((canvas.width - w) / 2) + ((a.x + 0.5) * w) / a.sw;
        const cy = Math.floor((canvas.height - h) / 2) + ((a.y + 0.5) * h) / a.sh;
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

// 这一小块里离十字的颜色最近的像素，每个通道差多少（取差得最多的那个通道）。
function poseDistanceOf(pixels: number[][]): number {
    return Math.min(
        ...pixels.map((p) => Math.max(...p.map((v, i) => Math.abs(v - (POSE_COLOR[i] ?? 0))))),
    );
}

async function poseDistance(
    page: Page,
    source: { width: number; height: number },
    x: number,
    y: number,
): Promise<number> {
    return poseDistanceOf(await overlayPixels(page, source, x, y));
}

// 这一小块里最亮的通道值：黑图上什么都没画的地方整块都接近 0。
async function brightest(
    page: Page,
    source: { width: number; height: number },
    x: number,
    y: number,
): Promise<number> {
    return Math.max(...(await overlayPixels(page, source, x, y)).flat());
}

// 原图 2448×2048 的黑图留着一帧；试跑结果：定位的十字在中间，卡尺的两个边缘点在左下、右下。
const BIG = { width: 2448, height: 2048 };

function keepBigFrameWithResults() {
    fake.flows.set("top", flowFile("top", LINE_FLOW));
    keepFrames({ seq: 3, second: 3, ...BIG, image: black(BIG.width, BIG.height) });
    const pose = (x: number, y: number) => ({
        x_px: x,
        y_px: y,
        angle_deg: 0,
        scale: 1,
        score: 0.9,
    });
    fake.tryReply = (_station, body) => ({
        status: 200,
        body: tryResult(
            body,
            { ...BIG, channels: 1 },
            {
                locate: { pose: { type: "Pose2D", value: pose(1224, 1024) } },
                caliper: {
                    measurements: { type: "std::vector<Measurement>", value: [] },
                    edges: {
                        type: "std::vector<Pose2D>",
                        value: [pose(612, 1536), pose(1836, 1536)],
                    },
                },
            },
        ),
    });
}

test("试跑结果画在图上：按原图坐标画；能按节点开关，再跑、窗口变大都照旧；出错了不画", async ({
    page,
}) => {
    // 面板里的图长边不超过 1024：服务缩小 3 倍给，结果按原图坐标画。
    const source = BIG;
    keepBigFrameWithResults();
    await openTry(page);
    const view = page.getByTestId("try-image");
    const layers = page.getByTestId("try-layers");
    const run = page.getByTestId("try-run");
    await expect(view).toHaveAttribute("data-image", "816x683");
    await expect(view).toHaveAttribute("data-shapes", "0");
    await expect(layers).toHaveCount(0);

    await run.click();
    await expect(view).toHaveAttribute("data-shapes", "3");
    // 没有东西可画的节点（写 PLC）不列。
    await expect(layers.locator("label")).toHaveText(["locate", "caliper"]);
    const near = 60; // 抗锯齿以后颜色差多少还算画上了
    expect(await poseDistance(page, source, 1224, 1024)).toBeLessThan(near);
    expect(await poseDistance(page, source, 612, 1536)).toBeLessThan(near);
    expect(await poseDistance(page, source, 1836, 1536)).toBeLessThan(near);
    expect(await brightest(page, source, 1224, 1536)).toBeLessThan(20);

    // 关掉定位：它的十字不画了，卡尺的边缘点还在；再跑一次也不画。
    const locate = layers.getByLabel("locate");
    await locate.uncheck();
    await expect(view).toHaveAttribute("data-shapes", "2");
    expect(await brightest(page, source, 1224, 1024)).toBeLessThan(20);
    expect(await poseDistance(page, source, 612, 1536)).toBeLessThan(near);
    await run.click();
    await expect.poll(() => fake.tryRequests.length).toBe(2);
    await expect(page.getByTestId("try-status")).toContainText("跑完了");
    await expect(locate).not.toBeChecked();
    await expect(view).toHaveAttribute("data-shapes", "2");
    expect(await brightest(page, source, 1224, 1024)).toBeLessThan(20);

    // 窗口变大：画布跟着变大重画，结果还在原图的那个位置上。
    const before = await view.evaluate((c: HTMLCanvasElement) => c.width);
    await page.setViewportSize({ width: 1920, height: 1080 });
    await expect
        .poll(() => view.evaluate((c: HTMLCanvasElement) => c.width))
        .toBeGreaterThan(before);
    expect(await poseDistance(page, source, 612, 1536)).toBeLessThan(near);
    expect(await poseDistance(page, source, 1836, 1536)).toBeLessThan(near);
    expect(await brightest(page, source, 1224, 1024)).toBeLessThan(20);

    await locate.check();
    await expect(view).toHaveAttribute("data-shapes", "3");
    expect(await poseDistance(page, source, 1224, 1024)).toBeLessThan(near);

    // 跑出错了：没有结果，图上什么都不画，也不列节点。
    fake.tryReply = () => ({
        status: 400,
        body: { error: { code: "InvalidArgument", reason: "", message: "bad flow" } },
    });
    await run.click();
    await expect(page.getByTestId("try-error")).toBeVisible();
    await expect(view).toHaveAttribute("data-shapes", "0");
    await expect(layers).toHaveCount(0);
    expect(await brightest(page, source, 1224, 1024)).toBeLessThan(20);
    expect(await brightest(page, source, 612, 1536)).toBeLessThan(20);
});

// 放大看的画布上，原图坐标 (x, y) 周围 5×5 个画布像素。和 TryZoom 一样算：框中心对着原图的 (cx, cy)，
// 一个原图像素占 zoom 个屏幕像素。
function zoomPixels(page: Page, x: number, y: number) {
    return page.getByTestId("try-zoom-image").evaluate(
        (canvas: HTMLCanvasElement, a) => {
            const k = Number(canvas.dataset.zoom) * (canvas.width / canvas.clientWidth);
            const px = canvas.width / 2 + (a.x + 0.5 - Number(canvas.dataset.cx)) * k;
            const py = canvas.height / 2 + (a.y + 0.5 - Number(canvas.dataset.cy)) * k;
            const data = canvas
                .getContext("2d")
                ?.getImageData(Math.round(px) - 2, Math.round(py) - 2, 5, 5).data;
            const out: number[][] = [];
            for (let i = 0; data !== undefined && i < data.length; i += 4) {
                out.push([data[i] ?? 0, data[i + 1] ?? 0, data[i + 2] ?? 0]);
            }
            return out;
        },
        { x, y },
    );
}

// 放大看的画布上，原图坐标 (x, y) 在页面上的位置（CSS 像素）。
async function zoomPoint(page: Page, x: number, y: number): Promise<{ x: number; y: number }> {
    const canvas = page.getByTestId("try-zoom-image");
    const box = await canvas.boundingBox();
    if (box === null) throw new Error("not visible");
    const zoom = Number(await canvas.getAttribute("data-zoom"));
    const cx = Number(await canvas.getAttribute("data-cx"));
    const cy = Number(await canvas.getAttribute("data-cy"));
    return {
        x: box.x + box.width / 2 + (x + 0.5 - cx) * zoom,
        y: box.y + box.height / 2 + (y + 0.5 - cy) * zoom,
    };
}

test("放大看图：定位十字对准白色像素的中心", async ({ page }) => {
    // 奇数宽高的图只有正中心一颗白点，适应窗口时它正对画布中心。直接取画布中央的像素，
    // 不用叠加代码里的坐标换算，半个原图像素的偏移在放大后就能看出来。
    const image: FakeImage = {
        width: 33,
        height: 33,
        channels: 1,
        render(w, h) {
            const pixels = new Uint8Array(w * h);
            pixels[16 * w + 16] = 255;
            return pixels;
        },
    };
    keepFrames({ seq: 3, second: 3, width: 33, height: 33, image });
    fake.tryReply = (_station, body) => ({
        status: 200,
        body: tryResult(body, image, {
            locate: { pose: { type: "Pose2D", value: { x_px: 16, y_px: 16, angle_deg: 0 } } },
        }),
    });
    await openTry(page);
    await page.getByTestId("try-run").click();
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "1");
    await page.getByTestId("try-zoom-open").click();
    const canvas = page.getByTestId("try-zoom-image");
    const center = () =>
        canvas.evaluate((c: HTMLCanvasElement) =>
            Array.from(c.getContext("2d")!.getImageData(c.width / 2, c.height / 2, 1, 1).data),
        );
    await expect(canvas).toHaveAttribute("data-shapes", "1");
    expect(Number(await canvas.getAttribute("data-zoom"))).toBeGreaterThan(10);
    expect(await center()).toEqual([...POSE_COLOR, 255]);
    await page.getByTestId("try-zoom").getByLabel("locate").uncheck();
    await expect(canvas).toHaveAttribute("data-shapes", "0");
    expect(await center()).toEqual([255, 255, 255, 255]);
});

test("放大看图：取原图；滚轮按光标缩放，拖动挪图；适应窗口、原图大小；能按节点开关；Esc 回到面板", async ({
    page,
}) => {
    keepBigFrameWithResults();
    await openTry(page);
    await page.getByTestId("try-run").click();
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "3");

    await page.getByTestId("try-zoom-open").click();
    const dialog = page.getByTestId("try-zoom");
    const zoomed = page.getByTestId("try-zoom-image");
    await expect(dialog).toBeVisible();
    // 取原图：长边 2448 不超过 4096，不缩小。
    await expect(zoomed).toHaveAttribute("data-image", "2448x2048");
    expect(fake.imageReads).toContain("frame top 3 2448");
    await expect(dialog.getByTestId("try-zoom-loading")).toHaveCount(0);
    await expect(zoomed).toHaveAttribute("data-shapes", "3");
    const near = 60;
    expect(poseDistanceOf(await zoomPixels(page, 1224, 1024))).toBeLessThan(near);
    expect(poseDistanceOf(await zoomPixels(page, 612, 1536))).toBeLessThan(near);
    const fit = Number(await zoomed.getAttribute("data-zoom"));
    // 适应窗口：整张图放得下（1280×720 的窗口，高度先顶到）。
    const box = await zoomed.boundingBox();
    expect(fit).toBeCloseTo(Math.min((box?.width ?? 0) / 2448, (box?.height ?? 0) / 2048), 2);

    // 滚轮在左下的边缘点上放大：放大了，光标下面还是它。
    const at = await zoomPoint(page, 612, 1536);
    await page.mouse.move(at.x, at.y);
    await page.mouse.wheel(0, -400);
    await expect
        .poll(async () => Number(await zoomed.getAttribute("data-zoom")))
        .toBeGreaterThan(fit * 1.5);
    const after = await zoomPoint(page, 612, 1536);
    expect(Math.abs(after.x - at.x)).toBeLessThan(1.5);
    expect(Math.abs(after.y - at.y)).toBeLessThan(1.5);
    expect(poseDistanceOf(await zoomPixels(page, 612, 1536))).toBeLessThan(near);

    // 按住拖动：图跟着鼠标走。
    await page.mouse.down();
    await page.mouse.move(at.x + 120, at.y - 80, { steps: 4 });
    await page.mouse.up();
    const moved = await zoomPoint(page, 612, 1536);
    expect(Math.abs(moved.x - (at.x + 120))).toBeLessThan(1.5);
    expect(Math.abs(moved.y - (at.y - 80))).toBeLessThan(1.5);
    expect(poseDistanceOf(await zoomPixels(page, 612, 1536))).toBeLessThan(near);

    // 原图大小：一个原图像素占一个屏幕像素；再适应窗口。
    await dialog.getByRole("button", { name: "原图大小" }).click();
    await expect(zoomed).toHaveAttribute("data-zoom", "1");
    await expect(dialog.getByTestId("try-zoom-level")).toHaveText("100%");
    await dialog.getByRole("button", { name: "放大" }).click();
    await expect(zoomed).toHaveAttribute("data-zoom", "1.5");
    await dialog.getByRole("button", { name: "适应窗口" }).click();
    await expect(zoomed).toHaveAttribute("data-zoom", String(fit));

    // 在放大的窗口里关掉定位：十字不画了；回到面板也是关着的。
    await dialog.getByTestId("try-layers").getByLabel("locate").uncheck();
    await expect(zoomed).toHaveAttribute("data-shapes", "2");
    expect(Math.max(...(await zoomPixels(page, 1224, 1024)).flat())).toBeLessThan(20);

    // 拖到放大的窗口上的文件不传成样图（传了会选上新样图、关掉窗口），也不让浏览器打开。
    const dropped = await zoomed.evaluate((el) => {
        const dt = new DataTransfer();
        dt.items.add(new File([new Uint8Array([1])], "放大时拖的.png", { type: "image/png" }));
        const init = { dataTransfer: dt, bubbles: true, cancelable: true };
        const over = new DragEvent("dragover", init);
        el.dispatchEvent(over);
        const drop = new DragEvent("drop", init);
        el.dispatchEvent(drop);
        return { over: over.defaultPrevented, drop: drop.defaultPrevented };
    });
    expect(dropped).toEqual({ over: true, drop: true });

    await page.keyboard.press("Escape");
    await expect(dialog).toHaveCount(0);
    await expect(page.getByTestId("try-zoom-open")).toBeFocused();
    expect(fake.uploads).toEqual([]);
    await expect(page.getByTestId("try-layers").getByLabel("locate")).not.toBeChecked();
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "2");

    // 双击面板里的图也能打开；原图取不来时说明，先看小图。
    fake.frames.get("top")?.splice(0);
    await page.getByTestId("try-image").dblclick();
    await expect(dialog.getByTestId("try-zoom-error")).toHaveText(
        /^取原图出错：.+，先看面板里的小图。$/,
    );
    await expect(zoomed).toHaveAttribute("data-image", "816x683");
    await dialog.getByRole("button", { name: "关闭" }).click();
    await expect(dialog).toHaveCount(0);
});

// 单色灰度图：用来按中心像素确认画布上是不是最新一轮的帧。
function solid(width: number, height: number, value: number): FakeImage {
    return { width, height, channels: 1, render: (w, h) => new Uint8Array(w * h).fill(value) };
}

test("02：输入框有未提交文字时自动试跑不发请求；Ctrl+S 先提交合法值再保存，非法值挡住并提示", async ({
    page,
}) => {
    keepFrames({ seq: 3, second: 3, width: 800, height: 600 });
    await openTry(page);
    await settled(page);

    await page.getByTestId("try-auto").check();
    await expect.poll(() => fake.tryRequests.length).toBe(1);
    await setMinScore(page, "0.82");
    await expect.poll(() => fake.tryRequests.length).toBe(2);
    expect(sentNodes(1)[0]?.params).toEqual({ min_score: 0.82 });

    // 输入非法文本 abc 期间零请求；改成合法但未提交的 0.69、保持焦点等待超过 500ms 仍零请求。
    const score = page.getByTestId("param-panel").locator('[data-param="min_score"] input');
    await score.fill("abc");
    await page.waitForTimeout(700);
    expect(fake.tryRequests).toHaveLength(2);
    await score.fill("0.69");
    await page.waitForTimeout(820);
    expect(fake.tryRequests).toHaveLength(2);

    // 回车后只发一次 0.69；再失焦、按 Esc、挪节点都不重复发。
    await score.press("Enter");
    await expect.poll(() => fake.tryRequests.length).toBe(3);
    expect(sentNodes(2)[0]?.params).toEqual({ min_score: 0.69 });
    await score.blur();
    await score.fill("abc");
    await score.press("Escape");
    await moveNode(page, "locate");
    await page.waitForTimeout(700);
    expect(fake.tryRequests).toHaveLength(3);

    // Ctrl+S：非法的挡住并提示；合法未提交的先写进流程再保存。
    await score.fill("xyz");
    await score.press("Control+s");
    await expect(score).toHaveAttribute("aria-invalid", "true");
    await expect(page.getByTestId("flow-run-note")).toContainText("填写有误");
    expect(fake.flowSaves).toHaveLength(0);

    await score.fill("0.75");
    await score.press("Control+s");
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    expect(fake.flowSaves).toHaveLength(1);
    const saved = fake.flowSaves[0]?.content as { nodes: Json[] };
    expect(saved.nodes[0]?.params).toEqual({ min_score: 0.75 });
});

test("01：重连收到 welcome 时重读留帧；同序号换了帧就清掉选择和结果并提示重选；延迟和失败时不跑旧帧", async ({
    page,
}) => {
    keepFrames({ seq: 1, second: 1, width: 64, height: 64, image: solid(64, 64, 20) });
    fake.tryReply = (_station, body) => {
        const frame = fake.frames
            .get("top")
            ?.find((f) => f.info.seq === (body.image as { frame?: number }).frame);
        const level = frame ? (frame.image.render(1, 1)[0] ?? 0) : -1;
        return {
            status: 200,
            body: tryResult(
                body,
                { width: 64, height: 64, channels: 1 },
                { locate: { mean: { type: "double", value: level } } },
            ),
        };
    };
    const socket1 = await openTry(page);
    const run = page.getByTestId("try-run");
    const result = page.getByTestId("try-result-locate");
    const view = page.getByTestId("try-image");

    await run.click();
    await expect(result).toContainText("mean：20");
    await expect(view).toHaveAttribute("data-image", "64x64");

    // 断线期间换成了新一轮同序号（第 1 件）、不同时间、灰度 235 的帧；并扣住重连后的 /frames 回复。
    let releaseFrames!: () => void;
    const framesGate = new Promise<void>((resolve) => (releaseFrames = resolve));
    await page.route(
        "**/api/v1/stations/top/frames",
        async (route) => {
            const response = await route.fetch();
            await framesGate;
            await route.fulfill({ response });
        },
        { times: 1 },
    );

    socket1.close(1001);
    await expect(page.getByTestId("disconnected")).toBeVisible();
    keepFrames({ seq: 1, second: 25, width: 64, height: 64, image: solid(64, 64, 235) });
    const { socket: socket2 } = await fake.accept();
    await expect(page.getByTestId("disconnected")).toHaveCount(0);

    // 留帧列表还在路上时，不能拿旧图点试跑。
    await expect(run).toBeDisabled();
    releaseFrames();

    // 重读后发现原来的（序号 + 时间）不在了：清掉选择和结果，提示重选，不能自动选新帧。
    await expect(page.getByTestId("try-notice")).toContainText("重新选");
    await expect(choice(page, "第 1 件")).toHaveAttribute("aria-pressed", "false");
    await expect(result).toHaveCount(0);
    await expect(run).toBeDisabled();

    // 手动选新帧后，底图和试跑结果都是 235。
    await choice(page, "第 1 件").click();
    await expect(choice(page, "第 1 件")).toHaveAttribute("aria-pressed", "true");
    await expect(run).toBeEnabled();
    await run.click();
    await expect(result).toContainText("mean：235");

    // 重连时 /frames 请求失败：同样清掉选择和结果，不能用未确认的旧帧试跑。
    await page.route(
        "**/api/v1/stations/top/frames",
        (route) =>
            route.fulfill({
                status: 500,
                contentType: "application/json",
                body: JSON.stringify({ error: { code: "Internal", reason: "", message: "boom" } }),
            }),
        { times: 1 },
    );
    socket2.close(1001);
    await expect(page.getByTestId("disconnected")).toBeVisible();
    await fake.accept();
    await expect(page.getByTestId("disconnected")).toHaveCount(0);
    await expect(page.getByTestId("try-list-error")).toBeVisible();
    await expect(result).toHaveCount(0);
    await expect(run).toBeDisabled();
});

test("09：节点改名复用 ID、删掉重建和撤销后清掉对不上的节点结果和图层，下一次试跑等待中也不留旧值", async ({
    page,
}) => {
    const judgeOp = operator(
        "judge.constant",
        "固定判定",
        [],
        [{ name: "ok", type: "bool", label: "合格" }],
    );
    fake.registry = { operators: [...OPERATORS, judgeOp], backends: [], camera_drivers: [] };
    fake.flows.set(
        "top",
        flowFile("top", {
            ...FLOW,
            nodes: [...FLOW.nodes, { id: "judge", op: "judge.constant", inputs: {} }],
        }),
    );
    keepFrames({ seq: 3, second: 3, width: 800, height: 600 });
    const pose = {
        type: "Pose2D",
        value: { x_px: 400, y_px: 300, angle_deg: 0, scale: 1, score: 0.95 },
    };
    const ok = { type: "bool", value: true };
    fake.tryReply = (_station, body) => ({
        status: 200,
        body: tryResult(
            body,
            { width: 800, height: 600, channels: 1 },
            Object.fromEntries(
                ((body.content as { nodes: { id: string; op: string }[] }).nodes ?? []).map((n) => [
                    n.id,
                    (n.op === "locate.shape_match" ? { pose } : { ok }) as Record<
                        string,
                        { type: string; value: unknown }
                    >,
                ]),
            ),
        ),
    });

    await openTry(page);
    await settled(page);
    const panel = page.getByTestId("param-panel");
    const run = page.getByTestId("try-run");

    await run.click();
    await expect(page.getByTestId("try-result-locate")).toContainText("1 个位姿");
    await expect(page.getByTestId("try-result-judge")).toContainText("ok：是");
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "1");
    await expect(page.getByTestId("try-layers")).toContainText("locate");

    // 改名复用 ID：locate → old，judge → locate。新的 locate 是 judge.constant，不能留旧位姿和图层。
    await node(page, "locate").locator(".flow-node-head").click();
    const idInput = panel.getByLabel("节点 ID");
    await idInput.fill("old");
    await idInput.press("Enter");
    await expect(page.getByTestId("try-result-old")).toHaveCount(0);
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "0");

    await node(page, "judge").locator(".flow-node-head").click();
    await idInput.fill("locate");
    await idInput.press("Enter");
    await expect(page.getByTestId("try-result-locate")).toHaveCount(0);
    await expect(page.getByTestId("try-outputs")).toHaveCount(0);
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "0");
    await expect(page.getByTestId("try-layers")).toHaveCount(0);

    // 重新试跑等待回复期间也不显示旧位姿；回来后才显示 bool。
    const release = await holdTry(page);
    await run.click();
    await expect(page.getByTestId("try-status")).toHaveText("正在试跑…");
    await expect(page.getByTestId("try-result-locate")).toHaveCount(0);
    await expect(page.getByTestId("try-outputs")).toHaveCount(0);
    await release();
    await expect(page.getByTestId("try-result-locate")).toContainText("ok：是");
    await expect(page.getByTestId("try-result-old")).toContainText("1 个位姿");

    // 删掉 old 再重建一个同名同算子的 old：旧结果和图层都要清掉。
    await node(page, "old").locator(".flow-node-head").click();
    await page.keyboard.press("Delete");
    await expect(node(page, "old")).toHaveCount(0);
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "0");
    // 窗口不宽时算子列表收起，放宽窗口再加节点。
    await page.setViewportSize({ width: 1920, height: 1080 });
    await page.getByTestId("flow-palette").locator('[data-op="locate.shape_match"]').click();
    await idInput.fill("old");
    await idInput.press("Enter");
    await expect(page.getByTestId("try-result-old")).toHaveCount(0);
    await expect(page.getByTestId("try-outputs")).toHaveCount(0);
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "0");

    // 对新建的 old 试跑一次后再撤销回删掉重建之前：结果对不上已撤销前的节点，不能错配。
    await run.click();
    await expect(page.getByTestId("try-result-old")).toContainText("1 个位姿");
    await page.getByTestId("flow-undo").click();
    await page.getByTestId("flow-undo").click();
    await page.getByTestId("flow-undo").click();
    // 现在恢复了原来的 old 节点（在删掉重建之前），刚才试跑是给新建的 old 跑的，结果应清掉。
    await expect(node(page, "old")).toBeVisible();
    await expect(page.getByTestId("try-result-old")).toHaveCount(0);
});

test("16：试跑加载出错带节点时（手动和自动、400 和 404）把节点标红；下次成功或流程改了以后清掉，不覆盖保存错误", async ({
    page,
}) => {
    keepFrames({ seq: 3, second: 3, width: 800, height: 600 });
    await openTry(page);
    await settled(page);
    const locateCard = node(page, "locate").locator(".flow-node");
    const run = page.getByTestId("try-run");

    // 手动试跑 400 带 node：节点选中并标红（.failed）。
    fake.tryReply = () => ({
        status: 400,
        body: {
            error: {
                code: "InvalidArgument",
                reason: "",
                message: 'node "locate": min_score out of range',
                node: "locate",
            },
        },
    });
    await run.click();
    await expect(page.getByTestId("try-error")).toContainText("节点 locate 有问题");
    await expect(locateCard).toHaveClass(/failed/);
    await expect(locateCard).toHaveClass(/selected/);

    // 流程改了以后清掉标红。
    await setMinScore(page, "0.6");
    await expect(locateCard).not.toHaveClass(/failed/);

    // 自动试跑 404 带 node：节点也标红，不强行改选中的节点。
    await page.getByTestId("flow-canvas").click({ position: { x: 5, y: 5 } });
    await expect(page.getByTestId("param-panel").getByLabel("节点 ID")).toHaveCount(0);
    fake.tryReply = () => ({
        status: 404,
        body: {
            error: {
                code: "NotFound",
                reason: "",
                message: 'node "locate": unknown operator',
                node: "locate",
            },
        },
    });
    await page.getByTestId("try-auto").check();
    await expect(page.getByTestId("try-error")).toContainText("节点 locate 有问题");
    await expect(locateCard).toHaveClass(/failed/);
    await expect(page.getByTestId("param-panel").getByLabel("节点 ID")).toHaveCount(0);

    // 下次试跑成功清掉标红。
    fake.tryReply = (_station, body) => ({
        status: 200,
        body: tryResult(body, { width: 800, height: 600, channels: 1 }),
    });
    await run.click();
    await expect(page.getByTestId("try-status")).toContainText("跑完了");
    await expect(locateCard).not.toHaveClass(/failed/);

    // 保存出错标红与试跑加载出错分开记：试跑成功清掉试跑错误，不覆盖保存错误。
    fake.saveReplies.push({
        status: 400,
        body: {
            error: {
                code: "InvalidArgument",
                reason: "",
                message: 'node "locate": bad template',
                node: "locate",
            },
        },
    });
    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-save-error")).toContainText("节点 locate 有问题");
    await expect(locateCard).toHaveClass(/failed/);
    await run.click();
    await expect(page.getByTestId("try-status")).toContainText("跑完了");
    await expect(locateCard).toHaveClass(/failed/);
});

test("08：留帧和样图分开读；工位未运行过（404 station_not_found）或单列表失败/挂起时，另一份列表仍可用", async ({
    page,
}) => {
    fake.samples.push(sample(1, "样图A.png", 320, 240));
    // 模拟冷启动未运行过：/frames 返回 404 station_not_found。
    await page.route("**/api/v1/stations/top/frames", (route) =>
        route.fulfill({
            status: 404,
            contentType: "application/json",
            body: JSON.stringify({
                error: {
                    code: "NotFound",
                    reason: "station_not_found",
                    message: "no station 'top' in the current or last run",
                },
            }),
        }),
    );

    await openTry(page);
    await expect(page.getByTestId("try-frames-note")).toHaveText("这个工位还没运行过，没有留帧");
    await expect(page.getByTestId("try-list-error")).toHaveCount(0);
    await expect(choices(page)).toHaveText(["样图A.png"]);
    await expect(choice(page, "样图A.png")).toHaveAttribute("aria-pressed", "true");
    await page.getByTestId("try-run").click();
    await expect(page.getByTestId("try-status")).toContainText("跑完了");

    // 关掉重开试跑面板，依然能看到并选中样图A。
    await page.getByTestId("flow-try-toggle").click();
    await page.getByTestId("flow-try-toggle").click();
    await expect(page.getByTestId("try-frames-note")).toHaveText("这个工位还没运行过，没有留帧");
    await expect(choices(page)).toHaveText(["样图A.png"]);
    await expect(choice(page, "样图A.png")).toHaveAttribute("aria-pressed", "true");

    // 单个列表挂起（超时前）：/frames 一直未返回，不自动选样图，但样图列表照常显示、手动点选即可试跑。
    await page.unroute("**/api/v1/stations/top/frames");
    let releaseSlowFrames!: () => void;
    const slowFrames = new Promise<void>((resolve) => (releaseSlowFrames = resolve));
    await page.route("**/api/v1/stations/top/frames", async (route) => {
        await slowFrames;
        await route.fulfill({
            status: 504,
            contentType: "application/json",
            body: JSON.stringify({
                error: { code: "DeadlineExceeded", reason: "", message: "timeout" },
            }),
        });
    });
    await page.getByTestId("flow-try-toggle").click();
    await page.getByTestId("flow-try-toggle").click();
    await expect(choices(page)).toHaveText(["样图A.png"]);
    await expect(choice(page, "样图A.png")).toHaveAttribute("aria-pressed", "false");
    await choice(page, "样图A.png").click();
    await expect(choice(page, "样图A.png")).toHaveAttribute("aria-pressed", "true");
    await expect(page.getByTestId("try-run")).toBeEnabled();
    await page.getByTestId("try-run").click();
    await expect(page.getByTestId("try-status")).toContainText("跑完了");
    releaseSlowFrames();
    await expect(page.getByTestId("try-list-error")).toBeVisible();
    await expect(choices(page)).toHaveText(["样图A.png"]);
});

test("08：有帧也有样图且留帧列表比样图慢回来时，默认选中最新的帧", async ({ page }) => {
    keepFrames({ seq: 3, second: 10, width: 320, height: 240 });
    fake.samples.push(sample(1, "样图A.png", 320, 240));
    let releaseFrames!: () => void;
    const framesGate = new Promise<void>((resolve) => (releaseFrames = resolve));
    await page.route("**/api/v1/stations/top/frames", async (route) => {
        await framesGate;
        await route.continue();
    });

    await openTry(page);
    // /samples 先回来期间先显示样图但不抢先自动选；等 /frames 回来后默认选第 3 件。
    await expect(choices(page)).toHaveText(["样图A.png"]);
    await expect(choice(page, "样图A.png")).toHaveAttribute("aria-pressed", "false");
    releaseFrames();
    await expect(choices(page)).toHaveText(["第 3 件", "样图A.png"]);
    await expect(choice(page, "第 3 件")).toHaveAttribute("aria-pressed", "true");
});

test("11：卡尺 value 为 null 且 fail 时显示“没测到”不写“超限”，节点摘要与详情一致", async ({
    page,
}) => {
    fake.flows.set("top", flowFile("top", LINE_FLOW));
    keepFrames({ seq: 3, second: 3, width: 800, height: 600 });
    fake.tryReply = (_station, body) => ({
        status: 200,
        body: tryResult(
            body,
            { width: 800, height: 600, channels: 1 },
            {
                caliper: {
                    measurements: {
                        type: "std::vector<Measurement>",
                        value: [
                            {
                                name: "宽度",
                                value: null,
                                unit: "mm",
                                lower: 10,
                                upper: 20,
                                verdict: "fail",
                            },
                            {
                                name: "长度",
                                value: 25,
                                unit: "mm",
                                lower: 10,
                                upper: 20,
                                verdict: "fail",
                            },
                        ],
                    },
                },
            },
        ),
    });
    await openTry(page);
    await settled(page);
    await page.getByTestId("try-run").click();

    const pill = page.getByTestId("try-result-caliper");
    await expect(pill).toContainText("宽度 — mm 没测到");
    await expect(pill).toContainText("长度 25 mm 超限");

    await node(page, "caliper").locator(".flow-node-head").click();
    const brief = page
        .getByTestId("try-outputs")
        .locator('[data-port="measurements"] .try-output-brief');
    await expect(brief).toHaveText("宽度 — mm 没测到；长度 25 mm 超限");
});

test("15：原图边长超过 65535 的超宽样图可在试跑面板正常显示", async ({ page }) => {
    fake.samples.push(sample(1, "超宽线扫.png", 70000, 64));
    await openTry(page);
    await expect(choices(page)).toHaveText(["超宽线扫.png"]);
    await expect(page.getByTestId("try-view-error")).toHaveCount(0);
    await expect(page.getByTestId("try-image")).toBeVisible();
});

test("10：原图 8191 宽非整除缩小后，放大到右边缘时结果与缩小图像素对齐", async ({ page }) => {
    // 8191 × 64 按 max_side=4096 缩小 2 倍得 4096 × 32：缩小图 (4094, 15) 对应原图 [8188, 8190) × [30, 32)，
    // 中心在原图坐标 (8188.5, 30.5)（加上半像素偏移即画布边界坐标 (8189, 31)）。
    const image: FakeImage = {
        width: 8191,
        height: 64,
        channels: 1,
        render(w, h) {
            const pixels = new Uint8Array(w * h);
            if (w === 4096 && h === 32) pixels[15 * w + 4094] = 255;
            return pixels;
        },
    };
    keepFrames({ seq: 3, second: 3, width: 8191, height: 64, image });
    fake.tryReply = (_station, body) => ({
        status: 200,
        body: tryResult(body, image, {
            locate: { pose: { type: "Pose2D", value: { x_px: 8188.5, y_px: 30.5, angle_deg: 0 } } },
        }),
    });
    await openTry(page);
    await page.getByTestId("try-run").click();
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "1");
    await page.getByTestId("try-zoom-open").click();
    const zoomed = page.getByTestId("try-zoom-image");
    await expect(zoomed).toHaveAttribute("data-image", "4096x32");

    // 放大到最大并把右边缘拖进画布中央，使原图坐标 (8189, 30.5) 落在视野里。
    const box = (await zoomed.boundingBox())!;
    const pt = await zoomPoint(page, 8189, 30.5);
    await page.mouse.move(pt.x, pt.y);
    for (let i = 0; i < 18; i++) await page.mouse.wheel(0, -1000);
    await expect.poll(async () => Number(await zoomed.getAttribute("data-zoom"))).toBe(32);
    await page.mouse.move(box.x + box.width - 40, box.y + box.height / 2);
    await page.mouse.down();
    await page.mouse.move(box.x + box.width / 2, box.y + box.height / 2);
    await page.mouse.up();

    // 定位十字中心在 (8188.5, 30.5)；关掉叠加后，列 4094 应覆盖 [8188, 8190)：
    // 像素 8189（中心 8189.5）应为白色 255，像素 8187（中心 8187.5）应为黑色 0。
    expect(poseDistanceOf(await zoomPixels(page, 8188.5, 30.5))).toBeLessThan(60);
    await page.getByTestId("try-zoom").getByLabel("locate").uncheck();
    await expect(zoomed).toHaveAttribute("data-shapes", "0");
    const rightHalf = await zoomPixels(page, 8189, 30.5);
    const leftOutside = await zoomPixels(page, 8187, 30.5);
    expect(rightHalf.every((p) => p[0] === 255 && p[1] === 255 && p[2] === 255)).toBe(true);
    expect(leftOutside.every((p) => p[0] === 0 && p[1] === 0 && p[2] === 0)).toBe(true);
});

test("建议 #140-2：自动试跑因断网失败不记入已完成，重连核对通过后自动补跑", async ({ page }) => {
    keepFrames({ seq: 1, second: 1, width: 320, height: 240 });
    await page.route("**/api/v1/stations/top/flow/try", (route) => route.abort(), { times: 1 });

    const socket = await openTry(page);
    await page.getByTestId("try-auto").check();
    await expect(page.getByTestId("try-error")).toContainText("连不上检测服务");
    expect(fake.tryRequests).toHaveLength(0);

    // 断线重连、核对留帧通过后，同一张图和流程自动补跑一次并成功。
    socket.close(1001);
    await fake.accept();
    await expect(page.getByTestId("try-status")).toContainText("跑完了");
    expect(fake.tryRequests).toHaveLength(1);
});

test("从记录看原图局部，带到流程页后等工程师点试跑", async ({ page }) => {
    fake.run.stations.unshift({ ...fake.run.stations[0]!, id: "side" });
    fake.recordImage = gradient(800, 600);
    keepFrames({ seq: 17, second: 3, width: 80, height: 60 });
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "记录", exact: true }).click();
    await page.locator("[data-record='42']").click();
    const inspect = async () => {
        await page.getByTestId("try-zoom-open").click();
        const canvas = page.getByTestId("try-zoom-image");
        await expect(canvas).toHaveAttribute("data-image", "800x600");
        await page.keyboard.press("1");
        await expect(canvas).toHaveAttribute("data-region", "42", { timeout: 3000 });
        await page.keyboard.press("Escape");
    };
    await inspect();
    await page.getByRole("button", { name: "在流程页试跑这张" }).click();
    await expect(page.getByTestId("flow-station")).toHaveValue("top");
    await expect(
        page.getByTestId("try-choices").getByRole("button", { name: "记录 #42" }),
    ).toHaveAttribute("aria-pressed", "true");
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-image", "800x600");
    await inspect();
    expect(fake.imageReads.filter((r) => r === "region 42").length).toBeGreaterThanOrEqual(2);
    expect(fake.tryRequests).toHaveLength(0);
    expect(fake.lockRequests).toHaveLength(0);
    await page.getByTestId("try-run").click();
    await expect.poll(() => fake.tryRequests.length).toBe(1);
    expect(fake.tryRequests[0]?.body.image).toEqual({ record: 42 });
    expect(fake.tryRequests[0]?.station).toBe("top");
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("try-choices").locator('[aria-pressed="true"]')).toHaveText(
        "记录 #42",
    );
});

test("记录工位已移除时，留在流程页直接选择另一个工位", async ({ page }) => {
    fake.run.stations[0]!.id = "side";
    fake.flows.set("side", flowFile("side", FLOW));
    fake.recordImage = gradient(800, 600);
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "记录", exact: true }).click();
    await page.locator("[data-record='42']").click();
    await page.getByRole("button", { name: "在流程页试跑这张" }).click();

    const warning = page.getByText(/没有这条记录的工位 top/);
    const selector = page.getByTestId("flow-station");
    await expect(warning).toBeVisible();
    await expect(selector).toHaveValue("");
    await expect(page.getByTestId("try-panel")).toHaveCount(0);
    await selector.selectOption("side");
    await expect(warning).toHaveCount(0);
    await expect(selector).toHaveValue("side");
    await expect(page.getByTestId("flow-path")).toHaveText("side.json");
    await expect(page.getByTestId("flow-edit")).toBeEnabled();
    await expect(page.getByTestId("try-panel")).toHaveCount(0);
    expect(fake.tryRequests).toHaveLength(0);
    expect(fake.lockRequests).toHaveLength(0);
});

test("多相机分开选样图，点节点切换相机，混合来源不叠加", async ({ page }) => {
    fake.stationFile = {
        revision: "fedcba9876543210",
        content: {
            version: 2,
            stations: [
                {
                    id: "top",
                    flow: "flows/top.json",
                    cameras: [{ input: "image" }, { input: "side" }],
                },
            ],
        },
    };
    fake.flows.set(
        "top",
        flowFile("top", {
            ...LINE_FLOW,
            inputs: [
                { name: "image", type: "Image" },
                { name: "side", type: "Image" },
            ],
        }),
    );
    fake.samples.push(sample(1, "上面.png", 320, 240), sample(2, "侧面.png", 480, 300));
    fake.tryReply = (_station, body) => {
        const value = tryResult(body, { width: 320, height: 240, channels: 1 });
        for (const n of value.nodes) {
            n.input = n.id === "locate" ? "side" : null;
            n.outputs = { pose: { type: "Pose2D", value: { x_px: 10, y_px: 20, angle_deg: 0 } } };
        }
        return { status: 200, body: value };
    };
    await openTry(page);
    await page.getByLabel("side 样图").selectOption({ label: "侧面.png" });
    await page.getByTestId("try-run").click();
    await expect(page.getByTestId("try-status")).toContainText("跑完了");
    expect(fake.tryRequests[0]?.body.image).toEqual({ samples: { image: 1, side: 2 } });
    const panel = page.getByTestId("try-panel");
    const view = page.getByTestId("try-image");
    await panel.getByRole("button", { name: "image", exact: true }).click();
    await expect(view).toHaveAttribute("data-image", "320x240");
    await expect(view).toHaveAttribute("data-shapes", "0");
    await node(page, "locate").locator(".flow-node-head").click();
    await expect(view).toHaveAttribute("data-image", "480x300");
    await expect(view).toHaveAttribute("data-shapes", "1");
    expect(fake.tryRequests).toHaveLength(1);
    await page.getByRole("button", { name: "删掉样图 上面.png" }).click();
    await expect(page.getByTestId("try-notice")).toContainText("重新选择整件样图");
    await expect(page.getByTestId("try-run")).toBeDisabled();
});

test("留帧和记录一次选择整件，切换相机只换图，换机前的记录说明原因", async ({ page }) => {
    fake.stationFile = {
        revision: "fedcba9876543210",
        content: {
            version: 2,
            stations: [
                {
                    id: "top",
                    flow: "flows/top.json",
                    cameras: [{ input: "image" }, { input: "side" }],
                },
            ],
        },
    };
    fake.recordInputs = ["image", "side"];
    fake.recordImage = gradient(800, 600);
    keepFrames({ seq: 11, second: 3, width: 320, height: 240 });
    await openTry(page);
    const side = page.getByTestId("try-panel").getByRole("button", { name: "side", exact: true });
    const request = page.waitForRequest(
        (r) =>
            r.url().includes("/frames/11/image?") &&
            new URL(r.url()).searchParams.get("input") === "side",
    );
    await side.click();
    await request;
    await page.getByTestId("try-run").click();
    await expect(page.getByTestId("try-status")).toContainText("跑完了");
    expect(fake.tryRequests[0]?.body.image).toEqual({ frame: 11 });
    await page.getByTestId("flow-finish").click();
    await page.getByRole("button", { name: "记录", exact: true }).click();
    await page.locator("[data-record='42']").click();
    await page.getByRole("button", { name: "在流程页试跑这一件" }).click();
    fake.tryReply = () => ({
        status: 400,
        body: {
            error: { code: "InvalidArgument", reason: "images_mismatch", message: "mismatch" },
        },
    });
    await page.getByTestId("try-run").click();
    await expect(page.getByTestId("try-error")).toContainText("请重新选一件");
    expect(fake.tryRequests.at(-1)?.body.image).toEqual({ record: 42 });
});

test("8 台相机：选图框和“试跑”不用滚动就看得见，从留帧换到样图时先给每台都用上", async ({
    page,
}, testInfo) => {
    const names = ["image", "side", "back", "left", "right", "bottom", "angle-45", "angle-135"];
    fake.stationFile = {
        revision: "fedcba9876543210",
        content: {
            version: 2,
            stations: [
                {
                    id: "top",
                    flow: "flows/top.json",
                    cameras: names.map((input) => ({ input })),
                },
            ],
        },
    };
    fake.flows.set(
        "top",
        flowFile("top", { ...LINE_FLOW, inputs: names.map((name) => ({ name, type: "Image" })) }),
    );
    fake.samples.push(sample(1, "上面.png", 320, 240), sample(2, "侧面.png", 480, 300));
    keepFrames({ seq: 11, second: 3, width: 320, height: 240 });
    await page.setViewportSize({ width: 1366, height: 768 });
    await openTry(page);
    const panel = page.getByTestId("try-panel");
    const pick = (name: string) => page.getByLabel(`${name} 样图`);
    for (const name of names) await expect(pick(name)).toHaveValue("");
    await panel.getByRole("button", { name: "侧面.png", exact: true }).click();
    for (const name of names) {
        await expect(pick(name).locator("option:checked")).toHaveText("侧面.png");
        await expect(pick(name)).toBeInViewport({ ratio: 1 });
    }
    await pick("angle-135").selectOption({ label: "上面.png" });
    await expect(page.getByTestId("try-run")).toBeInViewport({ ratio: 1 });
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-image", "320x240");
    await page.screenshot({ path: testInfo.outputPath("try-8-1366x768.png") });
    await page.getByTestId("try-run").click();
    await expect(page.getByTestId("try-status")).toContainText("跑完了");
    expect(fake.tryRequests[0]?.body.image).toEqual({
        samples: { ...Object.fromEntries(names.map((name) => [name, 2])), "angle-135": 1 },
    });
    await page.setViewportSize({ width: 1920, height: 1080 });
    await expect(page.getByTestId("try-image")).toBeInViewport();
    await page.screenshot({ path: testInfo.outputPath("try-8-1920x1080.png") });
});
