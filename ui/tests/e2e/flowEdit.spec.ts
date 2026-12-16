// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 在画布上改流程：从算子列表拖进来、点一下加节点，从端口拉线（类型不对连不上并说明），选中按 Delete 删，
// 拖动节点（别的节点不跟着动），改节点 ID（连线、流程输出跟着改），勾流程输出，撤销、重做；锁丢了变成只读、
// 改动留着；有没保存的改动时完成、换工位、离开流程页、退出登录、关页面都要确认；界面认不全的流程文件不让改。
// 用假服务。

import { expect, type Locator, type Page, test } from "@playwright/test";
import type { OperatorInfo, PortInfo } from "../../src/api/types";
import { FakeStation, flowFile } from "./fakeStation";
import { watchPolicyViolations } from "./pages";

function port(name: string, type: string, label: string): PortInfo {
    return { name, type, label };
}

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

const OPERATORS: OperatorInfo[] = [
    operator(
        "locate.shape_match",
        "形状匹配",
        [port("image", "Image", "图像")],
        [port("pose", "Pose2D", "位姿")],
    ),
    operator(
        "measure.caliper",
        "卡尺测量",
        [port("image", "Image", "图像"), port("pose", "Pose2D", "参考位姿")],
        [port("measurements", "std::vector<Measurement>", "测量值")],
    ),
    operator(
        "judge.range",
        "范围判定",
        [port("values", "std::vector<Measurement>", "测量值")],
        [port("ok", "bool", "合格")],
    ),
    operator("io.modbus_tcp", "Modbus 输出", [port("value", "bool", "值")], [], true),
];

// 没写位置，界面自动排。caliper 的 pose、judge 的 values 还没接。
const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [
        { id: "locate", op: "locate.shape_match", inputs: { image: "input.image" } },
        { id: "caliper", op: "measure.caliper", inputs: { image: "input.image" } },
        { id: "judge", op: "judge.range", inputs: {} },
    ],
};

const UNSAVED = "正在改：有改动还没保存。这个流程锁在你手里，别人这时不能改。";
const CLEAN = "正在改：这个流程锁在你手里，别人这时不能改。";

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await FakeStation.start(["top", "side"]);
    fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
    fake.flows.set("top", flowFile("top", FLOW));
    fake.flows.set("side", flowFile("side", FLOW));
    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
});

test.afterEach(async () => {
    await fake.dispose();
});

function node(page: Page, id: string): Locator {
    return page.getByTestId(`rf__node-${id}`);
}

function edge(page: Page, id: string): Locator {
    return page.getByTestId(`rf__edge-${id}`);
}

async function center(locator: Locator): Promise<{ x: number; y: number }> {
    const b = await locator.boundingBox();
    if (b === null) throw new Error("not visible");
    return { x: b.x + b.width / 2, y: b.y + b.height / 2 };
}

function handle(page: Page, nodeId: string, portName: string): Locator {
    return page.locator(`[data-nodeid="${nodeId}"][data-handleid="${portName}"]`);
}

// 从一个端口按住拉到另一个端口放开。
async function drawLink(page: Page, from: Locator, to: Locator) {
    const a = await center(from);
    const b = await center(to);
    await page.mouse.move(a.x, a.y);
    await page.mouse.down();
    await page.mouse.move((a.x + b.x) / 2, (a.y + b.y) / 2, { steps: 5 });
    await page.mouse.move(b.x, b.y, { steps: 5 });
    await page.mouse.up();
}

// 点连线的中点（路径上的点，不是外框的中心）。
async function clickEdge(page: Page, id: string) {
    const p = await edge(page, id)
        .locator("path.react-flow__edge-path")
        .evaluate((path: SVGPathElement) => {
            const pt = path.getPointAtLength(path.getTotalLength() / 2);
            const m = path.getScreenCTM();
            if (m === null) throw new Error("no CTM");
            return { x: pt.x * m.a + pt.y * m.c + m.e, y: pt.x * m.b + pt.y * m.d + m.f };
        });
    await page.mouse.click(p.x, p.y);
}

async function testIds(page: Page, prefix: string): Promise<string[]> {
    const ids = await page
        .locator(`[data-testid^="${prefix}"]`)
        .evaluateAll((els) => els.map((e) => e.getAttribute("data-testid") ?? ""));
    return ids.map((id) => id.slice(prefix.length)).sort();
}

// 开始改、改完时画布重新挂载（左边多了、少了算子列表），重新适应窗口：等节点画出来、不再动。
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

async function startEditing(page: Page) {
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(node(page, "locate")).toBeVisible();
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);
    await settled(page);
}

test("连线、类型不对连不上、撤销和重做", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    await startEditing(page);

    await drawLink(page, handle(page, "locate", "pose"), handle(page, "caliper", "pose"));
    await expect(edge(page, "locate.pose->caliper.pose")).toHaveCount(1);
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);
    // 类型不对：连不上，说明原因。
    await drawLink(page, handle(page, "caliper", "measurements"), handle(page, "locate", "image"));
    await expect(page.getByTestId("flow-edit-notice")).toHaveText(
        "连不上：类型对不上：caliper.measurements 是 std::vector<Measurement>，locate.image 要 Image",
    );
    // 连上以后提示消失。
    await drawLink(page, handle(page, "caliper", "measurements"), handle(page, "judge", "values"));
    await expect(page.getByTestId("flow-edit-notice")).toHaveCount(0);
    await expect(edge(page, "caliper.measurements->judge.values")).toHaveCount(1);
    await expect
        .poll(() => testIds(page, "rf__edge-"))
        .toEqual([
            "caliper.measurements->judge.values",
            "input.image->caliper.image",
            "input.image->locate.image",
            "locate.pose->caliper.pose",
        ]);

    // 撤销：快捷键和按钮都行。
    await page.keyboard.press("Control+z");
    await expect(edge(page, "caliper.measurements->judge.values")).toHaveCount(0);
    await page.keyboard.press("Control+y");
    await expect(edge(page, "caliper.measurements->judge.values")).toHaveCount(1);
    await page.keyboard.press("Control+z");
    await page.getByTestId("flow-undo").click();
    await expect(edge(page, "locate.pose->caliper.pose")).toHaveCount(0);
    await expect(page.getByTestId("flow-undo")).toBeDisabled();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);
    // 重做回来。
    await page.getByTestId("flow-redo").click();
    await expect(edge(page, "locate.pose->caliper.pose")).toHaveCount(1);
    await page.keyboard.press("Control+Shift+z");
    await expect(edge(page, "caliper.measurements->judge.values")).toHaveCount(1);
    await expect(page.getByTestId("flow-redo")).toBeDisabled();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);
    expect(violations).toEqual([]);
});

test("算子列表按层分组、能搜索；拖进画布加节点，ID 自动起", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    await startEditing(page);
    const palette = page.getByTestId("flow-palette");

    // 按层分组，顺序同处理链；按中文名、算子名、说明都能搜。
    await expect(palette.locator("h3")).toHaveText(["定位", "测量", "判定", "对外输出"]);
    const search = palette.getByLabel("搜索算子");
    await search.fill("卡尺");
    await expect(palette.locator("[data-op]")).toHaveCount(1);
    await expect(palette.locator("h3")).toHaveText(["测量"]);
    await search.fill("MODBUS");
    await expect(palette.locator("[data-op]")).toHaveText(["Modbus 输出io.modbus_tcp"]);
    await search.fill("没有这个");
    await expect(palette).toContainText("没有找到。");
    await search.fill("卡尺");

    // 拖进画布：放在鼠标放下的地方，已经有 caliper 了，新的叫 caliper_2。
    const pane = page.getByTestId("flow-canvas").locator(".react-flow__pane");
    const box = await pane.boundingBox();
    if (box === null) throw new Error("no pane");
    const drop = { x: box.width - 160, y: 80 };
    await palette.locator('[data-op="measure.caliper"]').dragTo(pane, { targetPosition: drop });
    const added = node(page, "caliper_2");
    await expect(added.locator(".flow-node-title")).toHaveText("卡尺测量");
    const head = await center(added.locator(".flow-node-head"));
    expect(Math.abs(head.x - (box.x + drop.x))).toBeLessThan(3);
    expect(Math.abs(head.y - (box.y + drop.y))).toBeLessThan(3);
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);

    // 新节点能连线；撤销两步回到原样。
    await drawLink(page, handle(page, "input.image", "image"), handle(page, "caliper_2", "image"));
    await expect(edge(page, "input.image->caliper_2.image")).toHaveCount(1);
    await page.keyboard.press("Control+z");
    await page.keyboard.press("Control+z");
    await expect(added).toHaveCount(0);
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);
    expect(violations).toEqual([]);
});

test("选中按 Delete 删线、删节点，流程输入删不了；拖动节点，别的节点不动", async ({ page }) => {
    await startEditing(page);
    const others = ["input.image", "caliper", "judge"];
    const before = await Promise.all(others.map((id) => node(page, id).boundingBox()));

    // 拖 locate 的标题往右下挪。React Flow 移动超过 1 像素才开始拖，开始之前移动的不算：先挪 2 像素。
    const head = await center(node(page, "locate").locator(".flow-node-head"));
    await page.mouse.move(head.x, head.y);
    await page.mouse.down();
    await page.mouse.move(head.x + 2, head.y);
    const locateBefore = await node(page, "locate").boundingBox();
    await page.mouse.move(head.x + 62, head.y + 40, { steps: 5 });
    await page.mouse.move(head.x + 122, head.y + 80, { steps: 5 });
    await page.mouse.up();
    const locateAfter = await node(page, "locate").boundingBox();
    expect(Math.round((locateAfter?.x ?? 0) - (locateBefore?.x ?? 0))).toBe(120);
    expect(Math.round((locateAfter?.y ?? 0) - (locateBefore?.y ?? 0))).toBe(80);
    // 没写位置的节点没有跟着重排。
    expect(await Promise.all(others.map((id) => node(page, id).boundingBox()))).toEqual(before);
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);

    // 流程输入删不了，连着它的线也留着。
    await node(page, "input.image").locator(".flow-node-head").click();
    await page.keyboard.press("Delete");
    await expect(page.getByTestId("flow-edit-notice")).toHaveText("流程输入对应工位的相机，不能删");
    await expect(node(page, "input.image")).toBeVisible();
    await expect(edge(page, "input.image->locate.image")).toHaveCount(1);

    // 删线。
    await clickEdge(page, "input.image->locate.image");
    await expect(edge(page, "input.image->locate.image")).toHaveClass(/selected/);
    await page.keyboard.press("Delete");
    await expect(edge(page, "input.image->locate.image")).toHaveCount(0);
    await expect(page.getByTestId("flow-edit-notice")).toHaveCount(0);
    await expect(node(page, "locate").locator(".port-in")).toHaveAttribute("title", /没接/);

    // 删节点：连着它的线一起删。
    await node(page, "caliper").locator(".flow-node-head").click();
    await expect(node(page, "caliper").locator(".flow-node")).toHaveClass(/selected/);
    await page.keyboard.press("Delete");
    await expect(node(page, "caliper")).toHaveCount(0);
    await expect.poll(() => testIds(page, "rf__edge-")).toEqual([]);

    // 撤销三步：节点、线、位置都回来。
    await page.keyboard.press("Control+z");
    await expect(node(page, "caliper")).toBeVisible();
    await expect(edge(page, "input.image->caliper.image")).toHaveCount(1);
    await page.keyboard.press("Control+z");
    await expect(edge(page, "input.image->locate.image")).toHaveCount(1);
    await page.keyboard.press("Control+z");
    await expect(async () => {
        expect(await node(page, "locate").boundingBox()).toEqual(locateBefore);
    }).toPass();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);
});

test("勾流程输出；改节点 ID，不能用的标红，连线和流程输出跟着改；都能撤销", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    await startEditing(page);
    const output = (id: string) =>
        node(page, id).getByRole("button", { name: "输出", exact: true });

    // 没写 outputs：全部输出端口都是流程输出。点一下去掉 locate 的。
    for (const id of ["locate", "caliper", "judge"]) {
        await expect(output(id)).toHaveAttribute("aria-pressed", "true");
    }
    await output("locate").click();
    await expect(output("locate")).toHaveAttribute("aria-pressed", "false");
    await expect(output("locate")).toHaveClass(/off/);
    await expect(output("caliper")).toHaveAttribute("aria-pressed", "true");
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);
    await drawLink(page, handle(page, "caliper", "measurements"), handle(page, "judge", "values"));
    await expect(edge(page, "caliper.measurements->judge.values")).toHaveCount(1);

    // 节点 ID：不能用的标红、不改，Esc 放弃。
    await node(page, "caliper").locator(".flow-node-head").click();
    const panel = page.getByTestId("param-panel");
    const id = panel.getByLabel("节点 ID");
    const idRow = panel.locator(".param-id");
    await expect(id).toHaveValue("caliper");
    const rejected: [string, string][] = [
        ["", "节点 ID 不能空着"],
        ["2nd", "节点 ID 只能用字母、数字和下划线，不能以数字开头"],
        ["input", "input 留给流程输入，换一个"],
        ["locate", "已经有节点叫 locate 了"],
    ];
    for (const [text, problem] of rejected) {
        await id.fill(text);
        await id.press("Enter");
        await expect(idRow.locator(".param-note")).toHaveText(problem);
        await expect(idRow).toHaveClass(/problem/);
    }
    await id.press("Escape");
    await expect(id).toHaveValue("caliper");
    await expect(idRow).not.toHaveClass(/problem/);
    await expect(node(page, "caliper")).toBeVisible();

    // 改名：连线、流程输出跟着改，还选着它。
    await id.fill("width");
    await id.press("Enter");
    await expect(node(page, "caliper")).toHaveCount(0);
    await expect(node(page, "width").locator(".flow-node-id")).toHaveText("width");
    await expect(node(page, "width").locator(".flow-node")).toHaveClass(/selected/);
    await expect(id).toHaveValue("width");
    await expect
        .poll(() => testIds(page, "rf__edge-"))
        .toEqual([
            "input.image->locate.image",
            "input.image->width.image",
            "width.measurements->judge.values",
        ]);
    await expect(output("width")).toHaveAttribute("aria-pressed", "true");
    await expect(output("locate")).toHaveAttribute("aria-pressed", "false");

    // 撤销三步回到原样（焦点在输入框里，用按钮）。
    await page.getByTestId("flow-undo").click();
    await expect(node(page, "caliper")).toBeVisible();
    await expect(edge(page, "caliper.measurements->judge.values")).toHaveCount(1);
    await page.getByTestId("flow-undo").click();
    await expect(edge(page, "caliper.measurements->judge.values")).toHaveCount(0);
    await page.getByTestId("flow-undo").click();
    await expect(output("locate")).toHaveAttribute("aria-pressed", "true");
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);

    // 不改时“输出”只是标记，点不了。
    await page.getByTestId("flow-finish").click();
    await expect(page.getByTestId("flow-edit")).toBeVisible();
    await expect(node(page, "locate").getByRole("button", { name: "输出" })).toHaveCount(0);
    await expect(node(page, "locate").locator(".flow-output-mark")).toHaveText("输出");
    expect(violations).toEqual([]);
});

test("锁丢了只读、改动留着；完成要确认；关页面浏览器先问", async ({ page }) => {
    await startEditing(page);
    await drawLink(page, handle(page, "locate", "pose"), handle(page, "caliper", "pose"));
    await expect(edge(page, "locate.pose->caliper.pose")).toHaveCount(1);

    // 锁丢了：只读，改动留着；重新锁上接着改。
    fake.releaseFlowLock("top");
    await expect(page.getByTestId("flow-relock")).toBeVisible();
    await expect(page.getByTestId("flow-undo")).toBeDisabled();
    await expect(edge(page, "locate.pose->caliper.pose")).toHaveCount(1);
    await expect(node(page, "locate").locator(".react-flow__handle.connectable")).toHaveCount(0);
    await page.getByTestId("flow-relock").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);
    await expect(page.getByTestId("flow-undo")).toBeEnabled();

    // 完成：先确认；取消就接着改。
    await page.getByTestId("flow-finish").click();
    const dialog = page.getByTestId("confirm-dialog");
    await expect(dialog).toContainText("有改动还没保存，点“完成”会丢掉这些改动。");
    await dialog.getByRole("button", { name: "取消" }).click();
    await expect(dialog).toHaveCount(0);
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);
    await page.getByTestId("flow-finish").click();
    await dialog.getByRole("button", { name: "丢掉改动" }).click();
    await expect(page.getByTestId("flow-edit")).toBeVisible();
    await expect(edge(page, "locate.pose->caliper.pose")).toHaveCount(0);
    await expect.poll(() => fake.lockRequests.at(-1)).toBe("DELETE top");

    // 没改动时点“完成”不问。
    await page.getByTestId("flow-edit").click();
    await page.getByTestId("flow-finish").click();
    await expect(page.getByTestId("flow-edit")).toBeVisible();
    await expect(dialog).toHaveCount(0);

    // 关页面：浏览器先问。
    await page.getByTestId("flow-edit").click();
    await settled(page);
    await drawLink(page, handle(page, "locate", "pose"), handle(page, "caliper", "pose"));
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);
    const leaving = page.waitForEvent("dialog");
    await page.close({ runBeforeUnload: true });
    const asked = await leaving;
    expect(asked.type()).toBe("beforeunload");
    await asked.accept();
});

test("点算子加在画布中间；有没保存的改动时换工位、离开流程页、退出登录要确认", async ({ page }) => {
    await startEditing(page);
    const palette = page.getByTestId("flow-palette");
    const modbus = palette.locator('[data-op="io.modbus_tcp"]');
    await modbus.click();
    const added = node(page, "modbus_tcp");
    await expect(added.locator(".flow-badge.side-effects")).toHaveText("对外输出");
    // 加在画布中间附近，在画布里，不和别的节点叠在一起。
    const box = await added.boundingBox();
    const canvas = await page.getByTestId("flow-canvas").boundingBox();
    if (box === null || canvas === null) throw new Error("not visible");
    expect(box.x).toBeGreaterThan(canvas.x);
    expect(box.y).toBeGreaterThan(canvas.y);
    expect(box.x + box.width).toBeLessThan(canvas.x + canvas.width);
    expect(box.y + box.height).toBeLessThan(canvas.y + canvas.height);
    for (const id of ["input.image", "locate", "caliper", "judge"]) {
        const other = await node(page, id).boundingBox();
        if (other === null) throw new Error("not visible");
        const apart =
            box.x + box.width <= other.x ||
            other.x + other.width <= box.x ||
            box.y + box.height <= other.y ||
            other.y + other.height <= box.y;
        expect(apart, id).toBe(true);
    }
    // 锁丢了算子列表不能用，重新锁上又能用。
    fake.releaseFlowLock("top");
    await expect(modbus).toBeDisabled();
    await page.getByTestId("flow-relock").click();
    await expect(modbus).toBeEnabled();

    // 换工位：先确认，取消就留在原来的工位接着改。
    const dialog = page.getByTestId("confirm-dialog");
    await page.getByTestId("flow-station").selectOption("side");
    await expect(dialog).toContainText("有改动还没保存，换到工位 side 会丢掉这些改动。");
    await dialog.getByRole("button", { name: "取消" }).click();
    await expect(page.getByTestId("flow-station")).toHaveValue("top");
    await expect(added).toBeVisible();
    await page.getByTestId("flow-station").selectOption("side");
    await dialog.getByRole("button", { name: "丢掉改动" }).click();
    await expect(page.getByTestId("flow-station")).toHaveValue("side");
    await expect(node(page, "modbus_tcp")).toHaveCount(0);
    await expect.poll(() => fake.lockRequests.at(-1)).toBe("DELETE top");

    // 离开流程页、退出登录：先确认。
    await page.getByTestId("flow-edit").click();
    await modbus.click();
    await expect(added).toBeVisible();
    await page.getByRole("button", { name: "退出登录" }).click();
    await expect(dialog).toContainText("流程有改动还没保存，退出登录会丢掉这些改动。");
    await dialog.getByRole("button", { name: "取消" }).click();
    await page.getByRole("button", { name: "运行", exact: true }).click();
    await expect(dialog).toContainText("流程有改动还没保存，离开流程页会丢掉这些改动。");
    await dialog.getByRole("button", { name: "取消" }).click();
    await expect(added).toBeVisible();
    await page.getByRole("button", { name: "运行", exact: true }).click();
    await dialog.getByRole("button", { name: "丢掉改动" }).click();
    await expect(page.getByRole("button", { name: "运行", exact: true })).toHaveAttribute(
        "aria-pressed",
        "true",
    );
    await expect.poll(() => fake.lockRequests.at(-1)).toBe("DELETE side");
    // 改动丢了：再换页面不用确认。
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(node(page, "locate")).toBeVisible();
    await page.getByRole("button", { name: "运行", exact: true }).click();
    await expect(dialog).toHaveCount(0);
});

test("界面认不全的流程文件不让改", async ({ page }) => {
    fake.flows.set(
        "top",
        flowFile("top", { ...FLOW, nodes: [...FLOW.nodes, { op: "judge.range" }] }),
    );
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(page.getByTestId("flow-problems")).toHaveText("第 4 个节点没有 id 或 op，没画");
    await expect(page.getByTestId("flow-edit")).toBeDisabled();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(
        "流程文件里有界面认不全的地方（见上面），先手工改好才能在这里改。",
    );
});

test("14：方向键移动节点记进撤销历史并写进流程位置，开关试跑面板不回弹，纯移动不触发自动试跑", async ({
    page,
}) => {
    fake.setRunState("stopped");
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
    await startEditing(page);
    // 先把所有缺失输入接上，方便后面保存检查位置。
    await drawLink(page, handle(page, "locate", "pose"), handle(page, "caliper", "pose"));
    await drawLink(page, handle(page, "caliper", "measurements"), handle(page, "judge", "values"));
    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    const initialX =
        (fake.flowSaves[0]?.content as { nodes: { id: string; ui: { x: number } }[] }).nodes.find(
            (n) => n.id === "locate",
        )?.ui.x ?? 0;

    // 打开试跑面板并勾选自动试跑，等初始一次跑完。
    await page.getByTestId("flow-try-toggle").click();
    await page.getByTestId("try-auto").check();
    await expect.poll(() => fake.tryRequests.length).toBe(1);
    await settled(page);

    // 聚焦 locate 节点，连续按 5 次右方向键（每次移 5 像素），应合成一步撤销。
    await node(page, "locate").locator(".flow-node-head").click();
    await node(page, "locate").focus();
    const before = await node(page, "locate").boundingBox();
    for (let i = 0; i < 5; i++) await page.keyboard.press("ArrowRight");
    await expect(page.getByTestId("flow-undo")).toBeEnabled();
    await expect(page.getByTestId("flow-save")).toBeEnabled();
    const after = await node(page, "locate").boundingBox();
    expect((after?.x ?? 0) - (before?.x ?? 0)).toBeGreaterThan(2);

    // 纯移动不触发自动试跑。
    await page.waitForTimeout(700);
    expect(fake.tryRequests).toHaveLength(1);

    // 关闭再打开试跑面板（画布重建）：保存的位置不回弹；保存后文件内容含新位置。
    await page.getByTestId("flow-try-toggle").click();
    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    const savedX =
        (fake.flowSaves[1]?.content as { nodes: { id: string; ui: { x: number } }[] }).nodes.find(
            (n) => n.id === "locate",
        )?.ui.x ?? 0;
    expect(savedX).toBe(initialX + 25);

    // Ctrl+Z 一次回到原位置，Ctrl+Y 一次回到挪完的位置。
    await page.keyboard.press("Control+z");
    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    const undoneX =
        (fake.flowSaves[2]?.content as { nodes: { id: string; ui: { x: number } }[] }).nodes.find(
            (n) => n.id === "locate",
        )?.ui.x ?? 0;
    expect(undoneX).toBe(initialX);

    await page.keyboard.press("Control+y");
    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    const redoneX =
        (fake.flowSaves[3]?.content as { nodes: { id: string; ui: { x: number } }[] }).nodes.find(
            (n) => n.id === "locate",
        )?.ui.x ?? 0;
    expect(redoneX).toBe(initialX + 25);
});

test("05：流程含超过 2^53 的整数时禁用编辑并标明节点和参数名", async ({ page }) => {
    await page.route("**/api/v1/stations/top/flow", (route) =>
        route.fulfill({
            status: 200,
            contentType: "application/json",
            body: JSON.stringify({
                station: "top",
                path: "D:/OpenInspect/flows/top.json",
                shared_with: [],
                revision: "0123456789abcdef",
                content: {
                    ...FLOW,
                    nodes: FLOW.nodes.map((n) =>
                        n.id === "locate" ? { ...n, params: { seed: 1111111111111111 } } : n,
                    ),
                },
                text: null,
            }).replace("1111111111111111", "9007199254740993"),
        }),
    );
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(page.getByTestId("flow-edit")).toBeDisabled();
    await expect(page.getByTestId("flow-problems")).toContainText("节点 locate 的参数 seed");
});
