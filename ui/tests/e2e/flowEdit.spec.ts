// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 在画布上改流程：从端口拉线（类型不对连不上并说明），选中按 Delete 删，拖动节点（别的节点不跟着动），
// 撤销、重做；锁丢了变成只读、改动留着；有没保存的改动时点“完成”、关页面要确认；界面认不全的流程文件
// 不让改。用假服务。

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
    fake = await FakeStation.start(["top"]);
    fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
    fake.flows.set("top", flowFile("top", FLOW));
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

async function startEditing(page: Page) {
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(node(page, "locate")).toBeVisible();
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);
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
    expect(await testIds(page, "rf__edge-")).toEqual([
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
    expect(await testIds(page, "rf__edge-")).toEqual([]);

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
    await drawLink(page, handle(page, "locate", "pose"), handle(page, "caliper", "pose"));
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);
    const leaving = page.waitForEvent("dialog");
    await page.close({ runBeforeUnload: true });
    const asked = await leaving;
    expect(asked.type()).toBe("beforeunload");
    await asked.accept();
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
