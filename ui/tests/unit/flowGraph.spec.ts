// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程页的纯函数：解析流程文件（坏了的跳过并记下）、合成节点和连线、自动排布、端口类型的颜色和中文名。

import { expect, test } from "@playwright/test";
import type { OperatorInfo, PortInfo } from "../../src/api/types";
import {
    cameraInputs,
    newFlowContent,
    parseFlow,
    splitSourceKey,
    stationIds,
} from "../../src/flow/flowFile";
import {
    buildGraph,
    type FlowGraph,
    MISSING_OPERATOR_TEXT,
    textOutputs,
} from "../../src/flow/graph";
import {
    autoLayout,
    freeSpot,
    GAP_X,
    GAP_Y,
    layerOf,
    NODE_WIDTH,
    nodeSize,
    placeNodes,
} from "../../src/flow/layout";
import { isListType, portColor, typeLabel } from "../../src/flow/portTypes";

function port(name: string, type: string, label = ""): PortInfo {
    return { name, type, label };
}

function operator(name: string, inputs: PortInfo[], outputs: PortInfo[], label = ""): OperatorInfo {
    return {
        name,
        label,
        version: "1.0.0",
        license: "Apache-2.0",
        summary: `${name} summary`,
        side_effects: name.startsWith("io."),
        inputs,
        outputs,
        params: [],
    };
}

const OPERATORS = new Map(
    [
        operator("src", [port("image", "Image", "图像")], [port("pose", "Pose2D", "位姿")], "定位"),
        operator(
            "mid",
            [port("image", "Image"), port("pose", "Pose2D")],
            [port("values", "std::vector<Measurement>", "测量值")],
        ),
        operator("io.out", [port("values", "std::vector<Measurement>")], []),
        operator(
            "read.code",
            [port("image", "Image")],
            [port("count", "std::int64_t", "个数"), port("text", "std::string", "内容")],
            "读码",
        ),
    ].map((o) => [o.name, o]),
);

function graphOf(content: unknown): FlowGraph {
    const parsed = parseFlow(content);
    if (!parsed.ok) throw new Error(parsed.error);
    return buildGraph(parsed.flow, OPERATORS);
}

function flow(nodes: unknown[], extra: Record<string, unknown> = {}) {
    return {
        format: "openinspect.flow",
        version: 1,
        inputs: [{ name: "image", type: "Image" }],
        nodes,
        ...extra,
    };
}

test("解析流程：不是对象、没有 nodes 数组时出错；坏了的条目跳过并记下", () => {
    expect(parseFlow(null)).toEqual({ ok: false, error: "流程文件的内容不是 JSON 对象" });
    expect(parseFlow({ nodes: {} })).toEqual({ ok: false, error: "流程文件里没有 nodes 数组" });
    const parsed = parseFlow({
        name: "示例",
        inputs: [{ name: "image", type: "Image" }, { name: "image", type: "Image" }, { name: 1 }],
        nodes: [
            { id: "a", op: "src", inputs: { image: "input.image", bad: 3 }, ui: { x: 10, y: 20 } },
            { id: "a", op: "src" },
            { id: "b" },
            { id: "c", op: "mid", ui: { x: "1", y: 2 } },
        ],
        outputs: ["a.pose", 7],
        ui: { inputs: { image: { x: -100, y: 5 } } },
    });
    expect(parsed).toEqual({
        ok: true,
        flow: {
            name: "示例",
            inputs: [{ name: "image", type: "Image", position: { x: -100, y: 5 } }],
            nodes: [
                {
                    id: "a",
                    op: "src",
                    inputs: [["image", "input.image"]],
                    position: { x: 10, y: 20 },
                },
                { id: "c", op: "mid", inputs: [], position: null },
            ],
            outputs: ["a.pose"],
            partIdFrom: null,
            problems: [
                "流程输入 image 重复，只画了第一个",
                "第 3 个流程输入没有 name 或 type，没画",
                "节点 a 的输入 bad 不是字符串，没画这条线",
                "节点 ID a 重复，只画了第一个",
                "第 3 个节点没有 id 或 op，没画",
            ],
        },
    });
    const noOutputs = parseFlow(flow([]));
    expect(noOutputs.ok && noOutputs.flow.outputs).toBeNull();
});

test("工件编号取自：列出文字输出，选的不在、不是文字时说明", () => {
    const read = { id: "code", op: "read.code", inputs: { image: "input.image" } };
    const base = { inputs: [{ name: "image", type: "Image" }], nodes: [read], outputs: [] };
    const graph = graphOf({ ...base, part_id_from: "code.text" });
    expect(graph.problems).toEqual([]);
    expect(textOutputs(graph)).toEqual([{ key: "code.text", label: "读码 code：内容" }]);

    const problems = (from: unknown) => graphOf({ ...base, part_id_from: from }).problems;
    expect(problems("code.count")).toEqual([
        "“工件编号取自”的 code.count 不是文字（std::int64_t）",
    ]);
    expect(problems("code.label")).toEqual(["“工件编号取自”的 code.label 不存在"]);
    expect(problems("input.image")).toEqual(["“工件编号取自”的 input.image 不存在"]);
    expect(problems("text")).toEqual(["“工件编号取自”的 text 不存在"]);
    expect(problems("")).toEqual([]);
    // 插件没加载：端口按引用推出来，不报。
    const missing = { ...read, op: "read.none" };
    expect(graphOf({ ...base, nodes: [missing], part_id_from: "code.text" }).problems).toEqual([]);
});

test("工位文件里的工位 ID 和来源键", () => {
    expect(
        stationIds({ stations: [{ id: "top" }, { id: 3 }, {}, { id: "side" }, { id: "top" }] }),
    ).toEqual(["top", "side"]);
    expect(stationIds(null)).toEqual([]);
    expect(stationIds({ stations: "x" })).toEqual([]);
    expect(splitSourceKey("input.image")).toEqual({ node: "input", port: "image" });
    expect(splitSourceKey("a.b.c")).toEqual({ node: "a", port: "b.c" });
    expect(splitSourceKey("abc")).toBeNull();
    expect(splitSourceKey(".a")).toBeNull();
    expect(splitSourceKey("a.")).toBeNull();
});

test("新建的流程：输入按工位的相机（input 默认 image），还没有节点", () => {
    const stations = {
        stations: [
            { id: "top", cameras: [{ driver: "d", id: "1" }] },
            {
                id: "side",
                cameras: [{ input: "left" }, { input: "right" }, { input: "left" }, "x", {}],
            },
        ],
    };
    expect(cameraInputs(stations, "top")).toEqual(["image"]);
    expect(cameraInputs(stations, "side")).toEqual(["left", "right", "image"]);
    expect(cameraInputs(stations, "back")).toEqual([]);
    expect(cameraInputs({ stations: [{ id: "top", cameras: "x" }] }, "top")).toEqual([]);
    expect(cameraInputs(null, "top")).toEqual([]);

    const content = newFlowContent(["image"]);
    expect(content).toEqual({
        format: "openinspect.flow",
        version: 1,
        inputs: [{ name: "image", type: "Image" }],
        nodes: [],
    });
    const parsed = parseFlow(content);
    expect(parsed.ok && parsed.flow.nodes).toEqual([]);
    expect(parsed.ok && parsed.flow.problems).toEqual([]);
});

test("节点和连线：中文名、流程输入、流程输出、插件没加载、端口的问题、类型不一致", () => {
    const g = graphOf(
        flow(
            [
                { id: "locate", op: "src", inputs: { image: "input.image" } },
                { id: "gauge", op: "mid", inputs: { image: "input.image", pose: "locate.pose" } },
                { id: "plc", op: "io.out", inputs: { values: "gauge.values" } },
                { id: "ghost", op: "nope", inputs: { image: "gauge.values" } },
                { id: "half", op: "mid", inputs: { image: "input.img", extra: "locate.pose" } },
                { id: "wrong", op: "mid", inputs: { image: "locate.pose", pose: "ghost.out" } },
            ],
            { outputs: ["gauge.values", "ghost.out", "locate.angle"] },
        ),
    );
    expect(g.nodes.map((n) => [n.id, n.kind, n.title, n.subtitle])).toEqual([
        ["input.image", "input", "相机图像", "image"],
        ["locate", "operator", "定位", "locate"],
        ["gauge", "operator", "mid", "gauge"],
        ["plc", "operator", "io.out", "plc"],
        ["ghost", "operator", "nope", "ghost"],
        ["half", "operator", "mid", "half"],
        ["wrong", "operator", "mid", "wrong"],
    ]);
    const byId = new Map(g.nodes.map((n) => [n.id, n]));
    expect(byId.get("input.image")?.outputs).toEqual([
        { name: "image", label: "图像", type: "Image", flowOutput: false, problem: null },
    ]);
    expect(byId.get("locate")?.tooltip).toBe("src\nsrc summary");
    expect(byId.get("plc")?.sideEffects).toBe(true);
    // 插件没加载：输出端口按别处的引用推出来，类型不知道。
    const ghost = byId.get("ghost");
    expect(ghost?.missing).toBe(true);
    expect(ghost?.tooltip).toBe(`nope\n${MISSING_OPERATOR_TEXT}`);
    expect(ghost?.inputs).toEqual([
        { name: "image", label: "image", type: null, flowOutput: false, problem: null },
    ]);
    expect(ghost?.outputs).toEqual([
        { name: "out", label: "out", type: null, flowOutput: true, problem: null },
    ]);
    // 流程输出只标写了的。
    expect(byId.get("gauge")?.outputs.map((p) => p.flowOutput)).toEqual([true]);
    expect(byId.get("half")?.outputs.map((p) => p.flowOutput)).toEqual([false]);
    // 端口的问题。
    expect(byId.get("half")?.inputs.map((p) => [p.name, p.problem])).toEqual([
        ["image", "连到的 input.img 不存在"],
        ["pose", "没接"],
        ["extra", "算子没有这个输入"],
    ]);
    expect(g.edges.map((e) => [e.id, e.type, e.mismatch])).toEqual([
        ["input.image->locate.image", "Image", false],
        ["input.image->gauge.image", "Image", false],
        ["locate.pose->gauge.pose", "Pose2D", false],
        ["gauge.values->plc.values", "std::vector<Measurement>", false],
        ["gauge.values->ghost.image", "std::vector<Measurement>", false],
        ["locate.pose->half.extra", "Pose2D", false],
        ["locate.pose->wrong.image", "Pose2D", true],
        ["ghost.out->wrong.pose", "Pose2D", false],
    ]);
    const edge = g.edges.find((e) => e.id === "input.image->gauge.image");
    expect(edge).toEqual({
        id: "input.image->gauge.image",
        source: "input.image",
        sourceHandle: "image",
        target: "gauge",
        targetHandle: "image",
        type: "Image",
        mismatch: false,
    });
    expect(g.problems).toEqual(["流程输出 locate.angle 不存在"]);
    // 不写 outputs：全部输出端口都是流程输出。
    const all = graphOf(flow([{ id: "locate", op: "src", inputs: { image: "input.image" } }]));
    expect(all.nodes[1]?.outputs.map((p) => p.flowOutput)).toEqual([true]);
});

test("分层：输入第 0 列，算子按最长的来源链；没有输入时从第 0 列开始；有环也有列号", () => {
    const g = graphOf(
        flow([
            { id: "locate", op: "src", inputs: { image: "input.image" } },
            { id: "gauge", op: "mid", inputs: { image: "input.image", pose: "locate.pose" } },
            { id: "plc", op: "io.out", inputs: { values: "gauge.values" } },
            { id: "lonely", op: "mid" },
        ]),
    );
    expect(Object.fromEntries(layerOf(g))).toEqual({
        "input.image": 0,
        locate: 1,
        gauge: 2,
        plc: 3,
        lonely: 1,
    });
    const noInputs = graphOf({
        nodes: [
            { id: "a", op: "mid" },
            { id: "b", op: "io.out" },
        ],
    });
    expect(Object.fromEntries(layerOf(noInputs))).toEqual({ a: 0, b: 0 });
    const cycle = graphOf(
        flow([
            { id: "a", op: "mid", inputs: { image: "input.image", pose: "b.pose" } },
            { id: "b", op: "src", inputs: { image: "a.values" } },
        ]),
    );
    const layers = layerOf(cycle);
    expect(layers.get("a")).toBeGreaterThan(0);
    expect(layers.get("b")).toBeGreaterThan(0);
});

function overlap(g: FlowGraph, positions: Map<string, { x: number; y: number }>): string[] {
    const found: string[] = [];
    g.nodes.forEach((a, i) => {
        for (const b of g.nodes.slice(i + 1)) {
            const pa = positions.get(a.id);
            const pb = positions.get(b.id);
            if (pa === undefined || pb === undefined) throw new Error("missing position");
            const sa = nodeSize(a);
            const sb = nodeSize(b);
            if (
                pa.x < pb.x + sb.width &&
                pb.x < pa.x + sa.width &&
                pa.y < pb.y + sb.height &&
                pb.y < pa.y + sa.height
            ) {
                found.push(`${a.id}/${b.id}`);
            }
        }
    });
    return found;
}

test("节点大小：按端口行数，带标记的高一行；和 CSS 里的高度一致", () => {
    const g = graphOf(
        flow([
            { id: "gauge", op: "mid", inputs: { image: "input.image" } },
            { id: "plc", op: "io.out" },
            { id: "ghost", op: "nope" },
        ]),
    );
    const sizes = Object.fromEntries(g.nodes.map((n) => [n.id, nodeSize(n)]));
    // 边框 2×2 + 标题 48 + 端口区上下 6×2 + 每行 26（+ 标记 24）。
    expect(sizes).toEqual({
        "input.image": { width: NODE_WIDTH, height: 4 + 48 + 12 + 26 },
        gauge: { width: NODE_WIDTH, height: 4 + 48 + 12 + 2 * 26 },
        plc: { width: NODE_WIDTH, height: 4 + 48 + 24 + 12 + 26 },
        ghost: { width: NODE_WIDTH, height: 4 + 48 + 24 + 12 + 26 },
    });
});

test("自动排：一列一列从左到右，同一列按文件顺序从上到下，各列竖直居中，不重叠", () => {
    const g = graphOf(
        flow([
            { id: "locate", op: "src", inputs: { image: "input.image" } },
            { id: "g1", op: "mid", inputs: { image: "input.image", pose: "locate.pose" } },
            { id: "g2", op: "mid", inputs: { image: "input.image", pose: "locate.pose" } },
            { id: "g3", op: "mid", inputs: { image: "input.image", pose: "locate.pose" } },
            { id: "plc", op: "io.out", inputs: { values: "g1.values" } },
        ]),
    );
    const p = autoLayout(g);
    const column = (x: number) => x / (NODE_WIDTH + GAP_X);
    expect(column(p.get("input.image")?.x ?? NaN)).toBe(0);
    expect(column(p.get("locate")?.x ?? NaN)).toBe(1);
    expect([p.get("g1")?.x, p.get("g2")?.x, p.get("g3")?.x].map((x) => column(x ?? NaN))).toEqual([
        2, 2, 2,
    ]);
    expect(column(p.get("plc")?.x ?? NaN)).toBe(3);
    // 第 2 列最高，从 0 开始，一个接一个；别的列和它竖直居中。
    const h = nodeSize(g.nodes[2] ?? g.nodes[0]!).height;
    expect([p.get("g1")?.y, p.get("g2")?.y, p.get("g3")?.y]).toEqual([
        0,
        h + GAP_Y,
        2 * (h + GAP_Y),
    ]);
    const tallest = 3 * h + 2 * GAP_Y;
    const locateHeight = nodeSize(g.nodes[1]!).height;
    expect(p.get("locate")?.y).toBe((tallest - locateHeight) / 2);
    expect(overlap(g, p)).toEqual([]);
});

test("写了位置的照用；只写了一部分时，没写的整块放到下面，不重叠", () => {
    const g = graphOf(
        flow(
            [
                {
                    id: "locate",
                    op: "src",
                    inputs: { image: "input.image" },
                    ui: { x: 500, y: 40 },
                },
                { id: "g1", op: "mid", inputs: { image: "input.image", pose: "locate.pose" } },
                { id: "g2", op: "mid", inputs: { image: "input.image", pose: "locate.pose" } },
            ],
            { ui: { inputs: { image: { x: 100, y: 0 } } } },
        ),
    );
    const p = placeNodes(g);
    expect(p.get("input.image")).toEqual({ x: 100, y: 0 });
    expect(p.get("locate")).toEqual({ x: 500, y: 40 });
    const fixedBottom = Math.max(
        0 + nodeSize(g.nodes[0]!).height,
        40 + nodeSize(g.nodes[1]!).height,
    );
    // g1、g2 在第 2 列、上下排；整块左边对齐写了位置的最左边，顶在它们下面两个间距处。
    expect(p.get("g1")).toEqual({ x: 100, y: fixedBottom + 2 * GAP_Y });
    expect(p.get("g2")?.x).toBe(100);
    expect(p.get("g2")?.y).toBe(fixedBottom + 2 * GAP_Y + nodeSize(g.nodes[2]!).height + GAP_Y);
    expect(overlap(g, p)).toEqual([]);

    // 全都写了：照用，不动。
    const all = graphOf(
        flow([{ id: "locate", op: "src", inputs: { image: "input.image" }, ui: { x: 7, y: 8 } }], {
            ui: { inputs: { image: { x: 1, y: 2 } } },
        }),
    );
    expect(Object.fromEntries(placeNodes(all))).toEqual({
        "input.image": { x: 1, y: 2 },
        locate: { x: 7, y: 8 },
    });
});

test("点一下加的节点：就近找空地", () => {
    const size = { width: NODE_WIDTH, height: 100 };
    // 没有别的节点：放在想放的地方。
    expect(freeSpot({ x: 10, y: 20 }, size, [])).toEqual({ x: 10, y: 20 });
    // 想放的地方有节点：先往下挪到刚好隔开 GAP_Y 的地方（半个节点一步，挪两步）。
    const one = [{ at: { x: 0, y: 0 }, size }];
    expect(freeSpot({ x: 0, y: 0 }, size, one)).toEqual({ x: 0, y: 100 + GAP_Y });
    // 下面也有节点：往上。
    const two = [...one, { at: { x: 0, y: 100 + GAP_Y }, size }];
    expect(freeSpot({ x: 0, y: 0 }, size, two)).toEqual({ x: 0, y: -(100 + GAP_Y) });
    // 只是挨得近（间距不到 GAP_Y）也算占了。
    const near = [{ at: { x: NODE_WIDTH + GAP_Y - 1, y: 0 }, size }];
    expect(freeSpot({ x: 0, y: 0 }, size, near)).not.toEqual({ x: 0, y: 0 });
    expect(freeSpot({ x: 0, y: 0 }, size, [{ at: { x: NODE_WIDTH + GAP_Y, y: 0 }, size }])).toEqual(
        { x: 0, y: 0 },
    );
});

test("端口类型：颜色、列表类型、中文名", () => {
    expect(portColor("Image")).toBe(portColor("std::vector<Image>"));
    expect(portColor("Pose2D")).not.toBe(portColor("Image"));
    expect(portColor(null)).toBe(portColor("SomethingNew"));
    expect(isListType("std::vector<Pose2D>")).toBe(true);
    expect(isListType("Pose2D")).toBe(false);
    expect(isListType(null)).toBe(false);
    expect(typeLabel("Image")).toBe("图像");
    expect(typeLabel("std::vector<Pose2D>")).toBe("位姿（多个）");
    expect(typeLabel("SomethingNew")).toBe("SomethingNew");
});
