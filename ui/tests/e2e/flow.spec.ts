// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程页（只看）：节点和连线对得上流程文件；没写位置的节点按依赖分层自动排开、不重叠；插件没加载的算子
// 标红、对外输出的算子带标记、流程输出的端口带标记；写了位置的照用；共用的流程写明；流程文件不在、不是 JSON、
// 工位文件有错时说明原因；收到 config_changed 重新读。注册表和流程由假服务给；最后一个测试用真的 oi_station。

import { expect, type Locator, type Page, test } from "@playwright/test";
import type { OperatorInfo, PortInfo } from "../../src/api/types";
import { FakeStation, flowFile } from "./fakeStation";
import { watchPolicyViolations } from "./pages";
import { TestStation } from "./station";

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
        [port("pose", "Pose2D", "位姿"), port("score", "double", "分数")],
    ),
    operator(
        "measure.caliper",
        "卡尺测量",
        [port("image", "Image", "图像"), port("pose", "Pose2D", "参考位姿")],
        [
            port("measurements", "std::vector<Measurement>", "测量值"),
            port("edges", "std::vector<Pose2D>", "边缘点"),
        ],
    ),
    operator(
        "judge.range",
        "范围判定",
        [port("values", "std::vector<Measurement>", "测量值")],
        [port("ok", "bool", "合格")],
    ),
    operator("io.modbus_tcp", "Modbus 输出", [port("value", "bool", "值")], [], true),
];

// 没写位置的流程：输入在第 0 列，locate、ghost 第 1 列，gauge、gauge2 第 2 列，judge 第 3 列，plc 第 4 列。
const LAYERED_FLOW = {
    format: "openinspect.flow",
    version: 1,
    name: "尺寸检测",
    inputs: [{ name: "image", type: "Image" }],
    nodes: [
        { id: "locate", op: "locate.shape_match", inputs: { image: "input.image" } },
        {
            id: "gauge",
            op: "measure.caliper",
            params: { length: 80 },
            inputs: { image: "input.image", pose: "locate.pose" },
        },
        {
            id: "gauge2",
            op: "measure.caliper",
            inputs: { image: "input.image", pose: "locate.pose" },
        },
        { id: "judge", op: "judge.range", inputs: { values: "gauge.measurements" } },
        { id: "plc", op: "io.modbus_tcp", inputs: { value: "judge.ok" } },
        { id: "ghost", op: "test.ghost", inputs: { image: "input.image" } },
    ],
    outputs: ["gauge.measurements", "judge.ok", "ghost.result"],
};

const LAYERED_EDGES = [
    "input.image->locate.image",
    "input.image->gauge.image",
    "locate.pose->gauge.pose",
    "input.image->gauge2.image",
    "locate.pose->gauge2.pose",
    "gauge.measurements->judge.values",
    "judge.ok->plc.value",
    "input.image->ghost.image",
];

async function box(locator: Locator) {
    const b = await locator.boundingBox();
    if (b === null) throw new Error("element is not visible");
    return b;
}

// SVG 的路径用 getBoundingClientRect：Playwright 的 boundingBox 对 SVG 算上了描边，会大几个像素。
function clientRect(locator: Locator) {
    return locator.evaluate((e) => {
        const r = e.getBoundingClientRect();
        return { x: r.x, y: r.y, width: r.width, height: r.height };
    });
}

async function testIds(page: Page, prefix: string): Promise<string[]> {
    const ids = await page
        .locator(`[data-testid^="${prefix}"]`)
        .evaluateAll((els) => els.map((e) => e.getAttribute("data-testid") ?? ""));
    return ids.map((id) => id.slice(prefix.length)).sort();
}

function node(page: Page, id: string): Locator {
    return page.getByTestId(`rf__node-${id}`);
}

function handle(page: Page, nodeId: string, portName: string, side: "source" | "target") {
    return page.locator(
        `.react-flow__handle.${side}[data-nodeid="${nodeId}"][data-handleid="${portName}"]`,
    );
}

// 连线的两头接在对的端口上：路径的外框左边是来源端口的右边，右边是目标端口的左边，上下是两个端口的中线。
async function expectEdgeConnects(page: Page, edge: string): Promise<void> {
    const [sourceKey, targetKey] = edge.split("->") as [string, string];
    const sourceDot = sourceKey.indexOf(".");
    const sourceNode =
        sourceKey.slice(0, sourceDot) === "input" ? sourceKey : sourceKey.slice(0, sourceDot);
    const sourcePort = sourceKey.slice(sourceDot + 1);
    const [targetNode, targetPort] = targetKey.split(".") as [string, string];
    const path = await clientRect(
        page.getByTestId(`rf__edge-${edge}`).locator("path.react-flow__edge-path"),
    );
    const from = await box(handle(page, sourceNode, sourcePort, "source"));
    const to = await box(handle(page, targetNode, targetPort, "target"));
    const fromY = from.y + from.height / 2;
    const toY = to.y + to.height / 2;
    expect(Math.abs(path.x - (from.x + from.width)), edge).toBeLessThan(3);
    expect(Math.abs(path.x + path.width - to.x), edge).toBeLessThan(3);
    expect(Math.abs(path.y - Math.min(fromY, toY)), edge).toBeLessThan(3);
    expect(Math.abs(path.y + path.height - Math.max(fromY, toY)), edge).toBeLessThan(3);
}

function overlaps(
    a: { x: number; y: number; width: number; height: number },
    b: { x: number; y: number; width: number; height: number },
) {
    return (
        a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height
    );
}

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await FakeStation.start(["top", "side"]);
    fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
    fake.flows.set("top", flowFile("top", LAYERED_FLOW));
});

test.afterEach(async () => {
    await fake.dispose();
});

async function openFlowPage(page: Page): Promise<void> {
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
}

test("节点和连线对得上流程文件，没写位置的按依赖分层排开、不重叠", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    const errors: string[] = [];
    page.on("pageerror", (e) => errors.push(e.message));
    await openFlowPage(page);

    await expect(page.getByTestId("flow-station")).toHaveValue("top");
    await expect(page.getByTestId("flow-name")).toHaveText("尺寸检测");
    await expect(page.getByTestId("flow-path")).toHaveText("top.json");
    await expect(page.getByTestId("flow-shared")).toHaveCount(0);
    await expect(page.locator(".react-flow__edge")).toHaveCount(LAYERED_EDGES.length);
    await expect
        .poll(() => testIds(page, "rf__node-"))
        .toEqual(["input.image", "locate", "gauge", "gauge2", "judge", "plc", "ghost"].sort());
    await expect.poll(() => testIds(page, "rf__edge-")).toEqual([...LAYERED_EDGES].sort());

    // 标题是中文名和节点 ID；流程输入画成“相机图像”。
    await expect(node(page, "input.image")).toContainText("相机图像");
    await expect(node(page, "locate").locator(".flow-node-title")).toHaveText("形状匹配");
    await expect(node(page, "locate").locator(".flow-node-id")).toHaveText("locate");
    await expect(node(page, "gauge").locator(".port-in")).toHaveText(["图像", "参考位姿"]);
    // 插件没加载的算子标红，输出端口按流程输出推出来；对外输出的带标记。
    await expect(node(page, "ghost").locator(".flow-node")).toHaveClass(/missing/);
    await expect(node(page, "ghost")).toContainText("插件没加载");
    await expect(node(page, "ghost").locator(".port-out")).toHaveText(["result输出"]);
    await expect(node(page, "plc")).toContainText("对外输出");
    await expect(node(page, "locate")).not.toContainText("对外输出");
    // 流程输出的端口带“输出”。
    await expect(node(page, "gauge").locator(".port-out .flow-output-mark")).toHaveCount(1);
    await expect(node(page, "gauge").locator(".port-out").first()).toContainText("输出");
    await expect(node(page, "gauge2").locator(".flow-output-mark")).toHaveCount(0);
    // 悬停显示类型。
    await expect(node(page, "gauge").locator(".port-out").first()).toHaveAttribute(
        "title",
        /类型：std::vector<Measurement>/,
    );

    // 每条线接在对的端口上。
    await expect(async () => {
        for (const edge of LAYERED_EDGES) await expectEdgeConnects(page, edge);
    }).toPass();

    // 按依赖分层从左到右，同一列按文件里的顺序从上到下，互不重叠。
    const ids = ["input.image", "locate", "gauge", "gauge2", "judge", "plc", "ghost"];
    const boxes = new Map<string, Awaited<ReturnType<typeof box>>>();
    for (const id of ids) boxes.set(id, await box(node(page, id)));
    const at = (id: string) => boxes.get(id) ?? { x: NaN, y: NaN, width: NaN, height: NaN };
    const columns = [["input.image"], ["locate", "ghost"], ["gauge", "gauge2"], ["judge"], ["plc"]];
    for (let c = 0; c < columns.length; c++) {
        const column = columns[c] ?? [];
        for (const id of column) {
            expect(Math.abs(at(id).x - at(column[0] ?? "").x), id).toBeLessThan(1);
            const next = columns[c + 1]?.[0];
            if (next !== undefined) expect(at(id).x + at(id).width, id).toBeLessThan(at(next).x);
        }
        for (let i = 1; i < column.length; i++) {
            const above = at(column[i - 1] ?? "");
            expect(above.y + above.height).toBeLessThan(at(column[i] ?? "").y);
        }
    }
    for (let i = 0; i < ids.length; i++) {
        for (let j = i + 1; j < ids.length; j++) {
            const a = ids[i] ?? "";
            const b = ids[j] ?? "";
            expect(overlaps(at(a), at(b)), `${a} and ${b}`).toBe(false);
        }
    }
    // 整个流程都在画布里（打开时适应窗口）。
    const canvas = await box(page.getByTestId("flow-canvas"));
    for (const id of ids) {
        expect(at(id).x).toBeGreaterThanOrEqual(canvas.x);
        expect(at(id).x + at(id).width).toBeLessThanOrEqual(canvas.x + canvas.width);
    }
    expect(violations).toEqual([]);
    expect(errors).toEqual([]);
});

test("写了位置的照用，没写的放到下面；共用的流程写明；换工位换流程", async ({ page }) => {
    fake.flows.set(
        "side",
        flowFile(
            "side",
            {
                format: "openinspect.flow",
                version: 1,
                inputs: [{ name: "image", type: "Image" }],
                nodes: [
                    {
                        id: "locate",
                        op: "locate.shape_match",
                        inputs: { image: "input.image" },
                        ui: { x: 400, y: 0 },
                    },
                    {
                        id: "gauge",
                        op: "measure.caliper",
                        inputs: { image: "input.image", pose: "locate.pose" },
                        ui: { x: 800, y: 300, note: "界面认不出的键照样留着" },
                    },
                    { id: "added", op: "judge.range", inputs: { values: "gauge.measurements" } },
                ],
                ui: { inputs: { image: { x: 0, y: 150 } } },
            },
            ["top"],
        ),
    );
    await openFlowPage(page);
    await expect(node(page, "ghost")).toBeVisible();
    await page.getByTestId("flow-station").selectOption("side");
    await expect(node(page, "added")).toBeVisible();
    await expect(node(page, "ghost")).toHaveCount(0);
    await expect(page.getByTestId("flow-shared")).toHaveText(
        "工位 top 也用这个流程文件，改了会一起变。",
    );
    await expect(page.getByTestId("flow-name")).toHaveCount(0);
    // 没写 outputs：全部输出端口都是流程输出。
    await expect(node(page, "locate").locator(".flow-output-mark")).toHaveCount(2);

    // 写了的位置之间的距离按文件（画面缩放了，按比例比）。
    // 切工位后画布会自动适应窗口。四个坐标要取自同一帧，避免跨越缩放前后。
    const { input, locate, gauge, added } = await page.evaluate(() => {
        function bounds(id: string) {
            const el = document.querySelector(`[data-testid="rf__node-${id}"]`);
            if (!el || el.getClientRects().length === 0) throw new Error("missing node " + id);
            const { x, y, width, height } = el.getBoundingClientRect();
            return { x, y, width, height };
        }
        return {
            input: bounds("input.image"),
            locate: bounds("locate"),
            gauge: bounds("gauge"),
            added: bounds("added"),
        };
    });
    const scale = locate.width / 240;
    expect(Math.abs(locate.x - input.x - 400 * scale)).toBeLessThan(2);
    expect(Math.abs(locate.y - input.y + 150 * scale)).toBeLessThan(2);
    expect(Math.abs(gauge.x - input.x - 800 * scale)).toBeLessThan(2);
    expect(Math.abs(gauge.y - input.y - 150 * scale)).toBeLessThan(2);
    // 没写位置的放在全部写了位置的下面。
    for (const b of [input, locate, gauge]) expect(added.y).toBeGreaterThan(b.y + b.height);

    // 切回去：选的工位换页面以后还记着。
    await page.getByRole("button", { name: "运行", exact: true }).click();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(page.getByTestId("flow-station")).toHaveValue("side");
});

test("流程文件、工位文件有问题时说明原因；收到 config_changed 重新读", async ({ page }) => {
    fake.flows.set("side", flowFile("side", null));
    await page.goto(fake.url());
    const { socket } = await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(node(page, "locate")).toBeVisible();

    await page.getByTestId("flow-station").selectOption("side");
    await expect(page.getByTestId("flow-text")).toContainText("流程文件不是合法的 JSON");
    await expect(page.getByTestId("flow-text").locator("pre")).toHaveText("{");
    await expect(page.getByTestId("flow-canvas")).toHaveCount(0);

    // 别人在别的电脑上把流程文件改坏了一半：认不出的地方列出来，能画的照画。
    fake.flows.set(
        "side",
        flowFile("side", {
            format: "openinspect.flow",
            version: 1,
            inputs: [{ name: "image", type: "Image" }],
            nodes: [
                { id: "locate", op: "locate.shape_match", inputs: { image: "input.image" } },
                { id: "gauge", op: "measure.caliper", inputs: { image: "input.img" } },
                { op: "judge.range" },
            ],
            outputs: ["locate.angle"],
        }),
    );
    socket.sendJson({
        type: "config_changed",
        time: "2026-12-11T09:00:00.000+08:00",
        what: "flow",
        stations: ["side"],
        revision: "1111111111111111",
        by: "eng",
    });
    await expect(page.getByTestId("flow-problems")).toHaveText(
        "第 3 个节点没有 id 或 op，没画流程输出 locate.angle 不存在",
    );
    await expect(node(page, "gauge").locator(".port-problem")).toHaveCount(2);
    await expect(node(page, "gauge").locator(".port-in").first()).toHaveAttribute(
        "title",
        /连到的 input\.img 不存在/,
    );
    await expect(node(page, "gauge").locator(".port-in").last()).toHaveAttribute("title", /没接/);
    await expect(page.locator(".react-flow__edge")).toHaveCount(1);

    // 流程文件不在。
    fake.flows.delete("side");
    socket.sendJson({
        type: "config_changed",
        time: "2026-12-11T09:00:01.000+08:00",
        what: "station_file",
        stations: [],
        revision: "2222222222222222",
        by: "eng",
    });
    await expect(page.getByTestId("flow-error")).toHaveText(
        "这个工位的流程文件不存在：D:/OpenInspect/一号线/flows/side.json",
    );

    // 工位文件有错：服务不给读流程，说明工位文件的问题。
    fake.stationFileProblem = { code: "InvalidArgument", message: "station top: no cameras" };
    socket.sendJson({
        type: "config_changed",
        time: "2026-12-11T09:00:02.000+08:00",
        what: "station_file",
        stations: [],
        revision: "3333333333333333",
        by: "eng",
    });
    await expect(page.getByTestId("flow-error")).toHaveText(
        "工位文件有错，先把工位文件改好：station top: no cameras",
    );
    await expect(page.getByTestId("flow-station")).toHaveCount(0);
});

test("刚打开就碰上整页重画：连线照样画出来", async ({ page }) => {
    // 机器慢时，React Flow 量完节点可能刚好落在一次重画的中间，量好的端口位置会被丢掉。这里固定成这个时机：
    // 量好了先不报，等运行状态那几个字变了（重画已经写进页面、还没收尾）再报。
    await page.addInitScript(() => {
        const Original = window.ResizeObserver;
        const held: (() => void)[] = [];
        window.ResizeObserver = class extends Original {
            constructor(callback: ResizeObserverCallback) {
                super((entries, observer) => {
                    const isNode = entries.some((e) => e.target.matches(".react-flow__node"));
                    if (!isNode || document.body.dataset.released === "yes") {
                        callback(entries, observer);
                        return;
                    }
                    held.push(() => callback(entries, observer));
                    document.body.dataset.held = "yes";
                });
            }
        };
        new MutationObserver((records) => {
            const changed = records.some((r) =>
                r.target.parentElement?.matches("[data-testid=run-state]"),
            );
            if (!changed || held.length === 0) return;
            document.body.dataset.released = "yes";
            for (const report of held.splice(0)) report();
        }).observe(document, { subtree: true, characterData: true });
    });
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(page.locator("body")).toHaveAttribute("data-held", "yes");
    await expect(page.locator(".react-flow__edge")).toHaveCount(0);
    // 界面随后会再读一次运行状态，又重画一遍；挡住它，不然看不出来。
    await page.route("**/api/v1/run", () => {});
    fake.setRunState("stopped");
    await expect(page.locator("body")).toHaveAttribute("data-released", "yes");
    await expect(page.locator(".react-flow__edge").first()).toBeAttached();
});

test("真的检测服务：示例流程画出来", async ({ page }) => {
    const station = await TestStation.start();
    try {
        const violations = watchPolicyViolations(page);
        await page.goto(station.url());
        await page.getByRole("button", { name: "流程", exact: true }).click();
        await expect(page.getByTestId("flow-station")).toHaveValue("gray");
        await expect(page.getByTestId("flow-name")).toHaveText("亮点计数示例");
        await expect(node(page, "count").locator(".flow-node-title")).toHaveText(
            "亮点计数（示例）",
        );
        await expect(node(page, "input.image")).toContainText("相机图像");
        await expect.poll(() => testIds(page, "rf__edge-")).toEqual(["input.image->count.image"]);
        await expect(async () => {
            await expectEdgeConnects(page, "input.image->count.image");
        }).toPass();
        await expect(node(page, "count").locator(".flow-output-mark")).toHaveCount(1);
        expect(violations).toEqual([]);
    } finally {
        await station.dispose();
    }
});
