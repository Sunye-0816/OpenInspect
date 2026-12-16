// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 保存流程：写回去的内容（位置写进节点的 ui，界面不认识的字段原样留着，参数只写本来有的和改过的）、If-Match
// 带的版本；运行中“保存”变灰；出错时说明原因（运行中、锁丢了、别人改过、相机对不上、节点加载出错时把节点标红、
// 选中）；共用的流程先确认；别人保存了（config_changed）时没在改就重新读，正在改就等改完再读；保存前在界面上查
// 一遍，有问题列出来（点一项选中那个节点）；流程文件不在时新建。用假服务。

import { expect, type Locator, type Page, test } from "@playwright/test";
import type { OperatorInfo, ParamInfo, PortInfo } from "../../src/api/types";
import { FakeStation, flowFile } from "./fakeStation";
import { watchPolicyViolations } from "./pages";

function port(name: string, type: string, label: string): PortInfo {
    return { name, type, label };
}

function param(name: string, label: string, value: number): ParamInfo {
    return {
        name,
        label,
        description: `${name} for UI tests`,
        type: "double",
        default: value,
        min: 0,
        max: 1000,
        unit: "",
        choices: [],
        advanced: false,
    };
}

function operator(
    name: string,
    label: string,
    inputs: PortInfo[],
    outputs: PortInfo[],
    params: ParamInfo[],
): OperatorInfo {
    return {
        name,
        label,
        version: "1.0.0",
        license: "Apache-2.0",
        summary: `${name} for UI tests`,
        side_effects: false,
        inputs,
        outputs,
        params,
    };
}

const OPERATORS: OperatorInfo[] = [
    operator(
        "locate.shape_match",
        "形状匹配",
        [port("image", "Image", "图像")],
        [port("pose", "Pose2D", "位姿")],
        [param("min_score", "最低分", 0.5)],
    ),
    operator(
        "measure.caliper",
        "卡尺测量",
        [port("image", "Image", "图像"), port("pose", "Pose2D", "参考位姿")],
        [port("measurements", "std::vector<Measurement>", "测量值")],
        [param("length", "长度", 100), param("sigma", "平滑", 1.5)],
    ),
    operator(
        "judge.range",
        "范围判定",
        [port("values", "std::vector<Measurement>", "测量值")],
        [port("ok", "bool", "合格")],
        [],
    ),
];

// 界面不认识的字段：流程和节点的 description、顶层 ui 的 zoom、节点 ui 的 color。locate 写了位置，别的没写。
const FLOW = {
    format: "openinspect.flow",
    version: 1,
    name: "顶面",
    description: "keep me",
    inputs: [{ name: "image", type: "Image" }],
    nodes: [
        {
            id: "locate",
            op: "locate.shape_match",
            description: "找位置",
            inputs: { image: "input.image" },
            params: { min_score: 0.7 },
            ui: { x: 300, y: 40, color: "blue" },
        },
        {
            id: "caliper",
            op: "measure.caliper",
            inputs: { image: "input.image" },
            params: { length: 250 },
        },
        { id: "judge", op: "judge.range", inputs: {} },
    ],
    outputs: ["judge.ok"],
    ui: { zoom: 1.5 },
};

// 输入都接上了的流程。
const COMPLETE = {
    ...FLOW,
    nodes: FLOW.nodes.map((n) => {
        if (n.id === "caliper") return { ...n, inputs: { ...n.inputs, pose: "locate.pose" } };
        if (n.id === "judge") return { ...n, inputs: { values: "caliper.measurements" } };
        return n;
    }),
};

const UNSAVED = "正在改：有改动还没保存。这个流程锁在你手里，别人这时不能改。";
const RUNNING = "正在运行：停止运行以后才能保存、试跑（试跑会和产线抢 CPU、显卡），可以先改着。";
const CLEAN = "正在改：这个流程锁在你手里，别人这时不能改。";

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await FakeStation.start(["top", "side"]);
    fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
    fake.flows.set("top", flowFile("top", FLOW));
    fake.flows.set("side", flowFile("side", FLOW));
    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
    stopRun();
});

test.afterEach(async () => {
    await fake.dispose();
});

function stopRun() {
    fake.run = {
        ...fake.run,
        state: "stopped",
        stations: fake.run.stations.map((s) => ({ ...s, state: "stopped" })),
    };
}

function node(page: Page, id: string): Locator {
    return page.getByTestId(`rf__node-${id}`);
}

function edge(page: Page, id: string): Locator {
    return page.getByTestId(`rf__edge-${id}`);
}

function handle(page: Page, nodeId: string, portName: string): Locator {
    return page.locator(`[data-nodeid="${nodeId}"][data-handleid="${portName}"]`);
}

async function center(locator: Locator): Promise<{ x: number; y: number }> {
    const b = await locator.boundingBox();
    if (b === null) throw new Error("not visible");
    return { x: b.x + b.width / 2, y: b.y + b.height / 2 };
}

async function drawLink(page: Page, from: Locator, to: Locator) {
    const a = await center(from);
    const b = await center(to);
    await page.mouse.move(a.x, a.y);
    await page.mouse.down();
    await page.mouse.move((a.x + b.x) / 2, (a.y + b.y) / 2, { steps: 5 });
    await page.mouse.move(b.x, b.y, { steps: 5 });
    await page.mouse.up();
}

// 开始改、改完时画布重新挂载、适应窗口：等节点画出来、不再动。
async function settled(page: Page, id = "locate") {
    await expect(node(page, id)).toBeVisible();
    let last = "";
    await expect(async () => {
        const now = JSON.stringify(await node(page, id).boundingBox());
        const same = now === last;
        last = now;
        expect(same).toBe(true);
    }).toPass({ intervals: [100] });
}

async function open(page: Page) {
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(node(page, "locate")).toBeVisible();
}

async function startEditing(page: Page) {
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);
    await settled(page);
}

async function setParam(page: Page, nodeId: string, name: string, value: string) {
    await node(page, nodeId).locator(".flow-node-head").click();
    const input = page.getByTestId("param-panel").locator(`[data-param="${name}"] input`);
    await input.fill(value);
    await input.press("Enter");
}

type Json = Record<string, unknown>;

function savedNode(content: unknown, id: string): Json {
    const nodes = (content as { nodes: Json[] }).nodes;
    const found = nodes.find((n) => n.id === id);
    if (found === undefined) throw new Error(`no node ${id}`);
    return found;
}

test("保存：位置写进 ui，不认识的字段留着，参数只写本来有的和改过的；再保存用新版本；完成以后重新读", async ({
    page,
}) => {
    const violations = watchPolicyViolations(page);
    await open(page);
    await startEditing(page);
    await expect(page.getByTestId("flow-save")).toBeDisabled();

    await drawLink(page, handle(page, "locate", "pose"), handle(page, "caliper", "pose"));
    await drawLink(page, handle(page, "caliper", "measurements"), handle(page, "judge", "values"));
    await setParam(page, "caliper", "length", "300");
    // locate 只有一个参数，恢复默认值后连 params 一起删掉。
    await node(page, "locate").locator(".flow-node-head").click();
    await page
        .getByTestId("param-panel")
        .locator('[data-param="min_score"]')
        .getByRole("button", { name: "默认" })
        .click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);

    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-saved")).toHaveText(
        "保存好了，原来的文件备份在 backups/20261211_093000_001_flow_top.json。",
    );
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);
    await expect(page.getByTestId("flow-save")).toBeDisabled();
    expect(fake.flowSaves).toHaveLength(1);
    const first = fake.flowSaves[0];
    expect(first?.ifMatch).toBe("0123456789abcdef");
    const content = first?.content as Json;
    // 键的顺序、界面不认识的字段都照原样。
    expect(Object.keys(content)).toEqual([
        "format",
        "version",
        "name",
        "description",
        "inputs",
        "nodes",
        "outputs",
        "ui",
    ]);
    expect(content.description).toBe("keep me");
    expect(content.outputs).toEqual(["judge.ok"]);
    const ui = content.ui as { zoom: number; inputs: { image: { x: number; y: number } } };
    expect(ui.zoom).toBe(1.5);
    expect(Object.keys(ui.inputs.image)).toEqual(["x", "y"]);
    const locate = savedNode(content, "locate");
    expect(locate).toEqual({
        id: "locate",
        op: "locate.shape_match",
        description: "找位置",
        inputs: { image: "input.image" },
        ui: { x: 300, y: 40, color: "blue" },
    });
    const caliper = savedNode(content, "caliper");
    expect(caliper.inputs).toEqual({ image: "input.image", pose: "locate.pose" });
    expect(caliper.params).toEqual({ length: 300 });
    expect(Object.keys(caliper.ui as Json)).toEqual(["x", "y"]);
    const judge = savedNode(content, "judge");
    expect(judge.inputs).toEqual({ values: "caliper.measurements" });
    expect("params" in judge).toBe(false);

    // 接着改、再保存：If-Match 用上一次保存回来的版本。
    await node(page, "locate").getByRole("button", { name: "输出", exact: true }).click();
    await expect(page.getByTestId("flow-saved")).toHaveCount(0);
    await page.keyboard.press("Control+s");
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);
    expect(fake.flowSaves.map((s) => s.ifMatch)).toEqual(["0123456789abcdef", "0000000000000001"]);
    expect((fake.flowSaves[1]?.content as Json).outputs).toEqual(["judge.ok", "locate.pose"]);

    // 改完：重新读，看到的是保存的流程。
    const reads = fake.flowReads;
    await page.getByTestId("flow-finish").click();
    await expect(page.getByTestId("flow-edit")).toBeVisible();
    await expect.poll(() => fake.flowReads).toBe(reads + 1);
    await expect(edge(page, "locate.pose->caliper.pose")).toHaveCount(1);
    await expect(node(page, "locate").locator(".flow-output-mark")).toHaveText("输出");
    expect(violations).toEqual([]);
});

test("保存出错：运行中、锁丢了、别人改过、相机对不上、节点加载出错（标红、选中）", async ({
    page,
}) => {
    fake.flows.set("top", flowFile("top", COMPLETE));
    await open(page);
    await startEditing(page);
    await setParam(page, "caliper", "length", "300");
    const save = page.getByTestId("flow-save");
    const error = page.getByTestId("flow-save-error");

    // 别人刚开始运行，界面还没收到消息。
    fake.saveReplies.push({
        status: 409,
        body: {
            error: { code: "FailedPrecondition", reason: "running", message: "stop the run first" },
        },
    });
    await save.click();
    await expect(error).toHaveText("正在运行，不能保存。先停止运行再保存，改动还留着。");
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);

    // 锁在界面不知道的时候没了。
    const lock = fake.flowLocks.get("D:/OpenInspect/一号线/flows/top.json");
    fake.flowLocks.clear();
    await save.click();
    await expect(error).toContainText("这个流程已经不在你手里");
    if (lock !== undefined) fake.flowLocks.set(lock.lock.path, lock);

    fake.saveReplies.push({
        status: 412,
        body: {
            error: {
                code: "FailedPrecondition",
                reason: "revision_mismatch",
                message: "the file changed",
            },
        },
    });
    await save.click();
    await expect(error).toContainText("别人改过这个流程");
    await expect(error.locator("code")).toHaveCount(0);

    fake.saveReplies.push({
        status: 400,
        body: {
            error: {
                code: "InvalidArgument",
                reason: "inputs_mismatch",
                message: 'station "top" camera input "image" is not a flow input',
            },
        },
    });
    await save.click();
    await expect(error.locator("p")).toContainText("流程的输入和工位的相机对不上");
    await expect(error.locator("code")).toHaveText(
        'station "top" camera input "image" is not a flow input',
    );

    // 节点加载出错：标红、选中，参数面板显示它。
    await node(page, "judge").locator(".flow-node-head").click();
    fake.saveReplies.push({
        status: 400,
        body: {
            error: {
                code: "InvalidArgument",
                message: 'node "caliper": init failed: cannot read template "a.png"',
                node: "caliper",
            },
        },
    });
    await save.click();
    await expect(error.locator("p")).toHaveText(
        "节点 caliper 有问题，服务加载不了这个流程，没有保存。",
    );
    await expect(node(page, "caliper").locator(".flow-node")).toHaveClass(/failed/);
    await expect(page.getByTestId("param-panel").getByLabel("节点 ID")).toHaveValue("caliper");
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);

    // 改好再保存：说明和标红都没了。
    await setParam(page, "caliper", "length", "310");
    await save.click();
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    await expect(error).toHaveCount(0);
    await expect(node(page, "caliper").locator(".flow-node")).not.toHaveClass(/failed/);
    expect(fake.flowSaves).toHaveLength(6);
});

test("运行中“保存”变灰并说明原因，可以接着改；停止运行以后能保存", async ({ page }) => {
    fake.flows.set("top", flowFile("top", COMPLETE));
    await open(page);
    await startEditing(page);
    const save = page.getByTestId("flow-save");
    const note = page.getByTestId("flow-run-note");
    await expect(note).toHaveCount(0);

    fake.setRunState("starting");
    await expect(note).toHaveText(RUNNING);
    fake.setRunState("running");
    await setParam(page, "caliper", "length", "300");
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);
    await expect(save).toBeDisabled();
    await expect(save).toHaveAttribute("title", RUNNING);
    // Ctrl+S 也不保存。
    await page.keyboard.press("Control+s");
    await setParam(page, "caliper", "length", "310");
    expect(fake.flowSaves).toEqual([]);

    fake.setRunState("stopping");
    await expect(note).toHaveText(RUNNING);
    fake.setRunState("stopped");
    await expect(note).toHaveCount(0);
    await expect(save).toHaveAttribute("title", "Ctrl+S");
    await save.click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);
    expect(fake.flowSaves).toHaveLength(1);
});

test("共用的流程保存前确认；别人保存了：没在改时重新读，正在改时等改完再读", async ({ page }) => {
    fake.flows.set("top", flowFile("top", COMPLETE, ["side"]));
    await open(page);

    // 没在改：别人保存了就重新读。
    fake.changeFlowAsOther("top", {
        ...COMPLETE,
        nodes: [
            ...COMPLETE.nodes,
            { id: "check", op: "judge.range", inputs: { values: "caliper.measurements" } },
        ],
    });
    await expect(node(page, "check")).toBeVisible();

    await startEditing(page);
    await setParam(page, "caliper", "length", "300");
    const dialog = page.getByTestId("confirm-dialog");
    await page.getByTestId("flow-save").click();
    await expect(dialog).toContainText(
        "工位 side 也用这个流程文件，保存以后这个工位的流程也跟着变。",
    );
    await dialog.getByRole("button", { name: "取消" }).click();
    await expect(dialog).toHaveCount(0);
    expect(fake.flowSaves).toHaveLength(0);
    await page.getByTestId("flow-save").click();
    await dialog.getByRole("button", { name: "保存" }).click();
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    expect(fake.flowSaves).toHaveLength(1);
    expect(fake.flowSaves[0]?.ifMatch).toBe("0000000000000001");

    // 正在改：别人的保存先不读（不然改到一半的东西没了），改完再读。
    const locateOutput = node(page, "locate").getByRole("button", { name: "输出", exact: true });
    await locateOutput.click();
    await expect(locateOutput).toHaveAttribute("aria-pressed", "true");
    const reads = fake.flowReads;
    const runReads = fake.runReads;
    fake.changeFlowAsOther("top", COMPLETE);
    // 界面收到 config_changed 时会再读一次运行状态：读了就说明消息处理过了。
    await expect.poll(() => fake.runReads).toBe(runReads + 1);
    await page.waitForTimeout(300);
    expect(fake.flowReads).toBe(reads);
    await expect(node(page, "check")).toBeVisible();
    await expect(locateOutput).toHaveAttribute("aria-pressed", "true");
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);

    await page.getByTestId("flow-finish").click();
    await dialog.getByRole("button", { name: "丢掉改动" }).click();
    await expect.poll(() => fake.flowReads).toBe(reads + 1);
    await expect(node(page, "check")).toHaveCount(0);
    await expect(node(page, "locate").locator(".flow-output-mark")).toHaveCount(0);
});

test("保存前在界面上查一遍：有问题列出来不保存，点一项选中那个节点，改着列表跟着变；仍然保存交给服务查", async ({
    page,
}) => {
    const violations = watchPolicyViolations(page);
    await open(page);
    await startEditing(page);
    await setParam(page, "caliper", "length", "-5");
    const save = page.getByTestId("flow-save");
    const check = page.getByTestId("flow-check");
    await expect(check).toHaveCount(0);

    await save.click();
    await expect(check.locator("p")).toHaveText(
        "有 3 个问题，服务加载不了这个流程，改好再保存（点一项选中那个节点）：",
    );
    await expect(check.locator("li")).toHaveText([
        "节点 caliper 的输入“参考位姿”：没接",
        "节点 caliper 的参数“长度”：超出范围 0 ~ 1000",
        "节点 judge 的输入“测量值”：没接",
    ]);
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);
    expect(fake.flowSaves).toHaveLength(0);

    // 点一项：选中那个节点，挪到画布中间。
    const pane = page.getByTestId("flow-canvas").locator(".react-flow");
    const distance = async () => {
        const a = await center(pane);
        const b = await center(node(page, "judge"));
        return Math.hypot(a.x - b.x, a.y - b.y);
    };
    expect(await distance()).toBeGreaterThan(20);
    await check.getByRole("button", { name: "节点 judge 的输入“测量值”：没接" }).click();
    await expect(node(page, "judge").locator(".flow-node")).toHaveClass(/selected/);
    await expect(page.getByTestId("param-panel").getByLabel("节点 ID")).toHaveValue("judge");
    await expect.poll(distance).toBeLessThan(2);

    // 改着的时候列表跟着变。
    await drawLink(page, handle(page, "caliper", "measurements"), handle(page, "judge", "values"));
    await expect(check.locator("li")).toHaveCount(2);
    await expect(check.locator("p")).toContainText("有 2 个问题");

    // 仍然保存：交给服务查（假服务不查，照存）。
    await check.getByTestId("flow-save-anyway").click();
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    await expect(check).toHaveCount(0);
    expect(fake.flowSaves).toHaveLength(1);
    expect(savedNode(fake.flowSaves[0]?.content, "caliper").params).toEqual({ length: -5 });

    // 再点保存又查出来；都改好了列表收起，正常保存。
    await setParam(page, "caliper", "length", "5");
    await save.click();
    await expect(check.locator("li")).toHaveText(["节点 caliper 的输入“参考位姿”：没接"]);
    // 刚才把 judge 挪到了画布中间，locate 可能出了画布：先适应窗口再连线。
    await page.getByRole("button", { name: "适应窗口" }).click();
    await settled(page);
    await drawLink(page, handle(page, "locate", "pose"), handle(page, "caliper", "pose"));
    await expect(check).toHaveCount(0);
    await save.click();
    await expect.poll(() => fake.flowSaves.length).toBe(2);
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    expect(savedNode(fake.flowSaves[1]?.content, "caliper").params).toEqual({ length: 5 });
    expect(violations).toEqual([]);
});

test("流程文件不在：新建流程，输入按工位的相机，放了节点才能保存；第一次保存建文件，以后照常保存", async ({
    page,
}) => {
    const violations = watchPolicyViolations(page);
    fake.flows.delete("side");
    fake.cameraInputs.set("side", "cam");
    await open(page);
    await page.getByTestId("flow-station").selectOption("side");
    await expect(page.getByTestId("flow-lock-status")).toHaveText(
        "这个工位的流程文件还不存在。点“新建流程”从空流程开始改，保存时才建文件。",
    );
    await expect(page.getByTestId("flow-error")).toHaveCount(0);
    await expect(page.getByTestId("flow-path")).toHaveText("side.json");
    await expect(page.getByTestId("flow-path")).toHaveAttribute(
        "title",
        "D:/OpenInspect/一号线/flows/side.json",
    );
    await expect(node(page, "input.cam")).toBeVisible();
    await page.getByRole("button", { name: "新建流程" }).click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);
    expect(fake.lockRequests).toContain("POST side");
    const save = page.getByTestId("flow-save");
    await expect(save).toBeDisabled();

    // 加一个节点又删掉：有改动，但流程里没有节点，不能保存。
    await page.getByTestId("flow-palette").locator('[data-op="locate.shape_match"]').click();
    await node(page, "shape_match").locator(".flow-node-head").click();
    await page.keyboard.press("Delete");
    await expect(node(page, "shape_match")).toHaveCount(0);
    await save.click();
    await expect(page.getByTestId("flow-check").locator("li")).toHaveText([
        "流程里至少要有一个节点",
    ]);
    await page.getByTestId("flow-undo").click();
    await expect(page.getByTestId("flow-check").locator("li")).toHaveText([
        "节点 shape_match 的输入“图像”：没接",
    ]);
    // 列出问题以后画布变矮了，新加的节点可能出了画布：先适应窗口再连线。
    await page.getByRole("button", { name: "适应窗口" }).click();
    await settled(page, "shape_match");
    await drawLink(page, handle(page, "input.cam", "cam"), handle(page, "shape_match", "image"));
    await expect(page.getByTestId("flow-check")).toHaveCount(0);

    // 别人刚建好了这个文件：不覆盖。
    fake.flows.set("side", flowFile("side", COMPLETE));
    await save.click();
    await expect(page.getByTestId("flow-save-error")).toContainText("别人刚建好了这个流程文件");
    fake.flows.delete("side");

    await save.click();
    await expect(page.getByTestId("flow-saved")).toHaveText("保存好了，流程文件建好了。");
    await expect(page.getByTestId("flow-save-error")).toHaveCount(0);
    expect(fake.flowSaves.map((s) => [s.ifNoneMatch, s.ifMatch])).toEqual([
        ["*", null],
        ["*", null],
    ]);
    const created = fake.flowSaves[1]?.content as Json;
    expect(created.format).toBe("openinspect.flow");
    expect(created.inputs).toEqual([{ name: "cam", type: "Image" }]);
    expect("outputs" in created).toBe(false);
    expect((created.nodes as Json[]).map((n) => n.id)).toEqual(["shape_match"]);
    expect(savedNode(created, "shape_match").inputs).toEqual({ image: "input.cam" });
    expect(Object.keys((created.ui as { inputs: Json }).inputs)).toEqual(["cam"]);

    // 建好以后照常保存：If-Match 带建文件时回来的版本。
    await setParam(page, "shape_match", "min_score", "0.8");
    await page.keyboard.press("Control+s");
    await expect(page.getByTestId("flow-saved")).toContainText("原来的文件备份在");
    expect(fake.flowSaves.map((s) => [s.ifNoneMatch, s.ifMatch])).toEqual([
        ["*", null],
        ["*", null],
        [null, "0000000000000001"],
    ]);

    // 改完：重新读，看到的是建好的文件。
    const reads = fake.flowReads;
    await page.getByTestId("flow-finish").click();
    await expect.poll(() => fake.flowReads).toBe(reads + 1);
    await expect(page.getByTestId("flow-edit")).toHaveText("编辑");
    await expect(node(page, "shape_match")).toBeVisible();
    await expect(edge(page, "input.cam->shape_match.image")).toHaveCount(1);
    expect(violations).toEqual([]);
});

test("07：保存遇 412 或文件消失标记需重读；放弃改动后先重新读到新版本才能再编辑", async ({
    page,
}) => {
    fake.flows.set("top", flowFile("top", COMPLETE));
    await open(page);
    await startEditing(page);
    await setParam(page, "caliper", "length", "300");

    // 外部静默修改了磁盘上的文件（不推 config_changed）：length 变成了 139，版本变成 newrev。
    const updated = {
        ...COMPLETE,
        nodes: COMPLETE.nodes.map((n) =>
            n.id === "caliper" ? { ...n, params: { length: 139 } } : n,
        ),
    };
    fake.flows.set("top", {
        status: 200,
        body: {
            ...(flowFile("top", updated).body as object),
            revision: "1111222233334444",
        },
    });

    // 保存遇到 412 revision_mismatch：草稿仍保留。
    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-save-error")).toContainText("别人改过这个流程");
    await expect(
        page.getByTestId("param-panel").locator('[data-param="length"] input'),
    ).toHaveValue("300");

    // 扣住放弃改动后的重读 GET：重读完成前不能用旧快照点“编辑”。
    let releaseReload!: () => void;
    const reloadGate = new Promise<void>((resolve) => (releaseReload = resolve));
    await page.route(
        "**/api/v1/stations/top/flow",
        async (route) => {
            if (route.request().method() !== "GET") {
                await route.continue();
                return;
            }
            const response = await route.fetch();
            await reloadGate;
            await route.fulfill({ response });
        },
        { times: 1 },
    );

    const readsBefore = fake.flowReads;
    await page.getByTestId("flow-finish").click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "丢掉改动" }).click();
    await expect.poll(() => fake.flowReads).toBe(readsBefore + 1);
    await expect(page.getByTestId("flow-edit")).toHaveCount(0);
    releaseReload();

    // 重读完成后进入编辑看到新值 139，再改后用新版本保存成功。
    await expect(page.getByTestId("flow-edit")).toBeEnabled();
    await startEditing(page);
    await node(page, "caliper").locator(".flow-node-head").click();
    await expect(
        page.getByTestId("param-panel").locator('[data-param="length"] input'),
    ).toHaveValue("139");
    await setParam(page, "caliper", "length", "188");
    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    expect(fake.flowSaves.at(-1)?.ifMatch).toBe("1111222233334444");

    // 文件在编辑中被外部删掉（404 file_not_found）：放弃后重读变成“新建流程”。
    await setParam(page, "caliper", "length", "222");
    fake.flows.delete("top");
    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-save-error")).toContainText("已经不在了");
    const readsBeforeDelete = fake.flowReads;
    await page.getByTestId("flow-finish").click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "丢掉改动" }).click();
    await expect.poll(() => fake.flowReads).toBe(readsBeforeDelete + 1);
    await expect(page.getByTestId("flow-edit")).toHaveText("新建流程");
});

test("03：编辑中收到工位文件变更，保留草稿并重读共用名单；新增、变更或解除共用后按新名单重新确认", async ({
    page,
}) => {
    fake.flows.set("top", flowFile("top", COMPLETE, []));
    await open(page);
    await expect(page.getByTestId("flow-shared")).toHaveCount(0);
    await startEditing(page);
    await setParam(page, "caliper", "length", "185");

    // 另一会话改了工位文件，让 side 也共用 top 的流程文件：草稿 185 保留，提示共用，保存前弹出确认。
    fake.flows.set("top", flowFile("top", COMPLETE, ["side"]));
    fake.changeStationFile("other");
    await expect(page.getByTestId("flow-shared")).toContainText("工位 side 也用这个流程文件");
    await expect(
        page.getByTestId("param-panel").locator('[data-param="length"] input'),
    ).toHaveValue("185");

    const dialog = page.getByTestId("confirm-dialog");
    await page.getByTestId("flow-save").click();
    await expect(dialog).toContainText("工位 side 也用这个流程文件");
    expect(fake.flowSaves).toHaveLength(0);

    // 确认弹窗开着的时候，共用名单又加上了 bottom：旧确认作废并关闭弹窗，未发保存请求。
    fake.flows.set("top", flowFile("top", COMPLETE, ["side", "bottom"]));
    fake.changeStationFile("other");
    await expect(dialog).toHaveCount(0);
    await expect(page.getByTestId("flow-edit-notice")).toContainText("重新确认");
    await expect(page.getByTestId("flow-shared")).toContainText(
        "工位 side、bottom 也用这个流程文件",
    );
    expect(fake.flowSaves).toHaveLength(0);

    // 重新点保存，弹窗列出新名单 side、bottom，点确认才真正写入。
    await page.getByTestId("flow-save").click();
    await expect(dialog).toContainText("工位 side、bottom 也用这个流程文件");
    await dialog.getByRole("button", { name: "保存" }).click();
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    expect(fake.flowSaves).toHaveLength(1);
    expect(savedNode(fake.flowSaves[0]?.content, "caliper").params).toEqual({ length: 185 });

    // 解除共用后再改并保存：不再弹共用确认框（保持当前文件版本，只改共用名单）。
    await setParam(page, "caliper", "length", "190");
    fake.flows.set("top", {
        status: 200,
        body: { ...(fake.flows.get("top")!.body as object), shared_with: [] },
    });
    fake.changeStationFile("other");
    await expect(page.getByTestId("flow-shared")).toHaveCount(0);
    await page.getByTestId("flow-save").click();
    await expect(dialog).toHaveCount(0);
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    expect(fake.flowSaves).toHaveLength(2);
});

test("12：有对话框开着时（放弃改动、共用确认、换工位、放大看图），编辑快捷键不起作用", async ({
    page,
}) => {
    fake.flows.set("top", flowFile("top", COMPLETE, ["side"]));
    fake.frames.set("top", [
        {
            info: {
                seq: 1,
                frame_id: 1,
                time: "2026-12-11T09:00:01.000+08:00",
                width: 64,
                height: 64,
                channels: 1,
                depth: "u8",
            },
            image: { width: 64, height: 64, channels: 1, render: (w, h) => new Uint8Array(w * h) },
        },
    ]);
    await open(page);
    await startEditing(page);
    await setParam(page, "caliper", "length", "300");
    await node(page, "caliper").locator(".flow-node-head").click();
    const dialog = page.getByTestId("confirm-dialog");

    // 1. “放弃改动”对话框：Ctrl+S 不保存、Ctrl+Z 不撤销、Delete 不删节点。
    await page.getByTestId("flow-finish").click();
    await expect(dialog).toBeVisible();
    await page.keyboard.press("Control+s");
    await page.keyboard.press("Control+z");
    await page.keyboard.press("Delete");
    await page.waitForTimeout(150);
    expect(fake.flowSaves).toHaveLength(0);
    await dialog.getByRole("button", { name: "取消" }).click();
    await expect(node(page, "caliper")).toBeVisible();
    await expect(
        page.getByTestId("param-panel").locator('[data-param="length"] input'),
    ).toHaveValue("300");

    // 2. “保存共用的流程”确认框：Ctrl+S 不绕过确认直接写回，Ctrl+Z 不改历史。
    await page.getByTestId("flow-save").click();
    await expect(dialog).toContainText("保存共用的流程");
    await page.keyboard.press("Control+s");
    await page.keyboard.press("Control+z");
    await page.waitForTimeout(150);
    expect(fake.flowSaves).toHaveLength(0);
    await dialog.getByRole("button", { name: "取消" }).click();

    // 3. “换工位”确认框：Ctrl+S 不保存。
    await page.getByTestId("flow-station").selectOption("side");
    await expect(dialog).toContainText("换工位");
    await page.keyboard.press("Control+s");
    await page.keyboard.press("Control+z");
    await page.waitForTimeout(150);
    expect(fake.flowSaves).toHaveLength(0);
    await dialog.getByRole("button", { name: "取消" }).click();

    // 4. “放大看图”模态窗口：Ctrl+S 不保存、Ctrl+Z 不撤销。
    await page.getByTestId("flow-try-toggle").click();
    await expect(page.getByTestId("try-image")).toHaveAttribute("data-image", "64x64");
    await page.getByTestId("try-zoom-open").click();
    await expect(page.getByTestId("try-zoom")).toBeVisible();
    await page.keyboard.press("Control+s");
    await page.keyboard.press("Control+z");
    await page.waitForTimeout(150);
    expect(fake.flowSaves).toHaveLength(0);
    await page.keyboard.press("Escape");
    await expect(page.getByTestId("try-zoom")).toHaveCount(0);

    // 关掉对话框后快捷键照常工作：Ctrl+S 弹出共用确认框，Ctrl+Z 撤销。
    await page.keyboard.press("Control+s");
    await expect(dialog).toContainText("保存共用的流程");
    await dialog.getByRole("button", { name: "取消" }).click();
    await page.keyboard.press("Control+z");
    await expect(
        page.getByTestId("param-panel").locator('[data-param="length"] input'),
    ).toHaveValue("250");
});

test("C1：PLC 对外输出节点用到的输出没勾进流程输出时提示一行，但不挡保存", async ({ page }) => {
    const plcOp: OperatorInfo = {
        name: "io.modbus_tcp",
        label: "Modbus 输出",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "plc",
        side_effects: true,
        inputs: [port("values", "std::vector<Measurement>", "测量值")],
        outputs: [],
        params: [],
    };
    fake.registry = { operators: [...OPERATORS, plcOp], backends: [], camera_drivers: [] };
    const plcFlow = {
        format: "openinspect.flow",
        version: 1,
        inputs: [{ name: "image", type: "Image" }],
        nodes: [
            { id: "locate", op: "locate.shape_match", inputs: { image: "input.image" } },
            {
                id: "caliperA",
                op: "measure.caliper",
                inputs: { image: "input.image", pose: "locate.pose" },
            },
            {
                id: "caliperB",
                op: "measure.caliper",
                inputs: { image: "input.image", pose: "locate.pose" },
            },
            { id: "plc", op: "io.modbus_tcp", inputs: { values: "caliperB.measurements" } },
        ],
        outputs: ["caliperA.measurements"],
    };
    fake.flows.set("top", flowFile("top", plcFlow));
    await open(page);

    const warnings = page.getByTestId("flow-warnings");
    await expect(warnings).toContainText(
        "PLC 节点 plc 用到的 caliperB.measurements 没勾进流程输出，运行画面的总判定不算它",
    );

    // 不挡保存：改一个参数后能直接保存成功。
    await startEditing(page);
    await setParam(page, "caliperA", "length", "120");
    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-check")).toHaveCount(0);
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    expect(fake.flowSaves).toHaveLength(1);

    // 勾进流程输出后提示消失；取消勾选后重新出现。
    const toggleB = node(page, "caliperB").getByRole("button", { name: "输出", exact: true });
    await toggleB.click();
    await expect(warnings).toHaveCount(0);
    await toggleB.click();
    await expect(warnings).toContainText(
        "PLC 节点 plc 用到的 caliperB.measurements 没勾进流程输出，运行画面的总判定不算它",
    );
});
