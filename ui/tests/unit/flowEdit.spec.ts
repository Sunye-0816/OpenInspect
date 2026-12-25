// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 改流程的纯函数：每个操作返回新内容、原来的不动、不认识的字段留着；节点 ID 的规则和自动起名；删节点、
// 改名时连线和流程输出跟着改；连线的规则（类型、成环）；参数、流程输出、位置；撤销和重做。

import { expect, test } from "@playwright/test";
import type { OperatorInfo, PortInfo } from "../../src/api/types";
import {
    addNode,
    alignInputs,
    sameInputs,
    connect,
    connectionError,
    disconnect,
    editProblems,
    flowOutputs,
    nodeIdError,
    removeNodes,
    renameNode,
    resetParam,
    setFlowOutput,
    setParam,
    setPartIdFrom,
    setPositions,
    suggestNodeId,
} from "../../src/flow/edit";
import { parseFlow } from "../../src/flow/flowFile";
import { buildGraph, type FlowGraph } from "../../src/flow/graph";
import { record, redo, startHistory, undo } from "../../src/flow/history";

type Json = Record<string, unknown>;

function port(name: string, type: string): PortInfo {
    return { name, type, label: "" };
}

function operator(name: string, inputs: PortInfo[], outputs: PortInfo[]): OperatorInfo {
    return {
        name,
        label: "",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "",
        side_effects: false,
        inputs,
        outputs,
        params: [],
    };
}

const OPERATORS = new Map(
    [
        operator("locate.shape_match", [port("image", "Image")], [port("pose", "Pose2D")]),
        operator(
            "measure.caliper",
            [port("image", "Image"), port("pose", "Pose2D")],
            [port("measurements", "std::vector<Measurement>"), port("pose", "Pose2D")],
        ),
        operator("judge.range", [port("values", "std::vector<Measurement>")], [port("ok", "bool")]),
    ].map((o) => [o.name, o]),
);

function graphOf(content: unknown): FlowGraph {
    const parsed = parseFlow(content);
    if (!parsed.ok) throw new Error(parsed.error);
    return buildGraph(parsed.flow, OPERATORS);
}

// input.image → locate → gauge → judge，另有一个连到 locate 的 gauge2。
function sample(): Json {
    return {
        format: "openinspect.flow",
        version: 1,
        name: "示例",
        x_note: "界面不认识的顶层字段",
        inputs: [{ name: "image", type: "Image" }],
        nodes: [
            {
                id: "locate",
                op: "locate.shape_match",
                inputs: { image: "input.image" },
                description: "节点上界面不认识的字段",
            },
            {
                id: "gauge",
                op: "measure.caliper",
                params: { length: 80 },
                inputs: { image: "input.image", pose: "locate.pose" },
                ui: { x: 10, y: 20, color: "red" },
            },
            {
                id: "gauge2",
                op: "measure.caliper",
                inputs: { image: "input.image", pose: "locate.pose" },
            },
            { id: "judge", op: "judge.range", inputs: { values: "gauge.measurements" } },
        ],
        outputs: ["gauge.measurements", "judge.ok"],
        ui: { zoom: 1 },
    };
}

function node(content: Json, id: string): Json {
    const found = (content.nodes as Json[]).find((n) => n.id === id);
    if (found === undefined) throw new Error(`no node ${id}`);
    return found;
}

test("界面改不了的流程文件说明原因", () => {
    expect(editProblems(sample())).toEqual([]);
    expect(editProblems(null)).toEqual(["流程文件的内容不是 JSON 对象"]);
    const broken = sample();
    broken.outputs = "judge.ok";
    (broken.nodes as Json[]).push({ id: "x", op: "judge.range", inputs: [], params: 3 });
    (broken.nodes as Json[]).push({ op: "judge.range" });
    expect(editProblems(broken)).toEqual([
        "第 6 个节点没有 id 或 op，没画",
        "outputs 不是字符串数组",
        "节点 x 的 inputs 不是对象",
        "节点 x 的 params 不是对象",
    ]);

    // 05：超过 2^53 的整数（正负、参数及未知字段/ui）都挡住编辑。
    const unsafe = sample();
    (unsafe.nodes as Json[])[0]!.params = {
        seed: Number("9007199254740993"),
        ok: 9007199254740991,
    };
    unsafe.ui = { zoom: 1, tag: -9007199254740992 };
    unsafe.extra = { nested: [1.5, 9007199254740992] };
    const unsafeProblems = editProblems(unsafe);
    expect(unsafeProblems).toHaveLength(3);
    expect(unsafeProblems[0]).toContain("节点 locate 的参数 seed");
    expect(unsafeProblems[1]).toContain("ui.tag");
    expect(unsafeProblems[2]).toContain("extra.nested[1]");
});

test("节点 ID：规则、自动起名", () => {
    const content = sample();
    expect(nodeIdError(content, "caliper_3")).toBeNull();
    expect(nodeIdError(content, "_a1")).toBeNull();
    expect(nodeIdError(content, "")).toBe("节点 ID 不能空着");
    expect(nodeIdError(content, "1a")).toBe("节点 ID 只能用字母、数字和下划线，不能以数字开头");
    expect(nodeIdError(content, "卡尺")).toBe("节点 ID 只能用字母、数字和下划线，不能以数字开头");
    expect(nodeIdError(content, "a.b")).toBe("节点 ID 只能用字母、数字和下划线，不能以数字开头");
    expect(nodeIdError(content, "input")).toBe("input 留给流程输入，换一个");
    expect(nodeIdError(content, "gauge")).toBe("已经有节点叫 gauge 了");
    expect(nodeIdError(content, "gauge", "gauge")).toBeNull();

    expect(suggestNodeId(content, "measure.caliper")).toBe("caliper");
    expect(suggestNodeId(content, "locate.shape_match")).toBe("shape_match");
    expect(suggestNodeId(content, "io.modbus-tcp")).toBe("modbus_tcp");
    expect(suggestNodeId(content, "x.2d")).toBe("n_2d");
    expect(suggestNodeId(content, "x.input")).toBe("node");
    const taken = { ...sample(), nodes: [{ id: "caliper" }, { id: "caliper_2" }] };
    expect(suggestNodeId(taken, "measure.caliper")).toBe("caliper_3");
});

test("加节点、删节点：连线和流程输出跟着改，原来的内容不动", () => {
    const content = sample();
    const before = JSON.stringify(content);

    const added = addNode(content, "measure.caliper", { x: 100.4, y: 50.6 });
    expect(added.id).toBe("caliper");
    expect(node(added.content, "caliper")).toEqual({
        id: "caliper",
        op: "measure.caliper",
        inputs: {},
        ui: { x: 100, y: 51 },
    });
    expect(JSON.stringify(content)).toBe(before);

    const removed = removeNodes(content, ["locate", "gauge"]);
    expect((removed.nodes as Json[]).map((n) => n.id)).toEqual(["gauge2", "judge"]);
    // 连到删掉的节点的输入断开，别的输入留着。
    expect(node(removed, "gauge2").inputs).toEqual({ image: "input.image" });
    expect(node(removed, "judge").inputs).toEqual({});
    expect(removed.outputs).toEqual(["judge.ok"]);
    expect(removed.x_note).toBe("界面不认识的顶层字段");
    expect(JSON.stringify(content)).toBe(before);
    // 没改到的节点还是原来的对象。
    expect(removeNodes(content, ["judge"]).nodes).toContain(node(content, "locate"));
    expect(removeNodes(content, [])).toBe(content);
});

test("改名：连到它的输入和流程输出跟着改", () => {
    const content = sample();
    const renamed = renameNode(content, "gauge", "width");
    expect((renamed.nodes as Json[]).map((n) => n.id)).toEqual([
        "locate",
        "width",
        "gauge2",
        "judge",
    ]);
    expect(node(renamed, "width").ui).toEqual({ x: 10, y: 20, color: "red" });
    expect(node(renamed, "judge").inputs).toEqual({ values: "width.measurements" });
    expect(renamed.outputs).toEqual(["width.measurements", "judge.ok"]);
    // 名字只是前缀相同的不改。
    const prefixed = renameNode({ ...content, outputs: ["gauge2.pose"] }, "gauge", "g");
    expect(prefixed.outputs).toEqual(["gauge2.pose"]);
    expect(node(prefixed, "gauge2").inputs).toEqual({ image: "input.image", pose: "locate.pose" });
    expect(renameNode(content, "gauge", "gauge")).toBe(content);
});

test("连线：类型要相同、不能成环、换掉原来的线、断开", () => {
    const content = sample();
    const graph = graphOf(content);
    expect(connectionError(graph, "locate.pose", "gauge2", "pose")).toBeNull();
    expect(connectionError(graph, "input.image", "judge", "values")).toBe(
        "类型对不上：input.image 是 Image，judge.values 要 std::vector<Measurement>",
    );
    // 自己连自己成环。
    expect(connectionError(graph, "gauge.pose", "gauge", "pose")).toBe("连上以后流程成环了");
    expect(connectionError(graph, "gauge2.measurements", "judge", "values")).toBeNull();
    expect(connectionError(graph, "gauge.measurements", "judge", "values")).toBeNull();
    expect(connectionError(graph, "nope.out", "judge", "values")).toBe("没有 nope.out 这个输出");
    expect(connectionError(graph, "gauge.pose", "judge", "nope")).toBe("没有 judge.nope 这个输入");
    expect(connectionError(graph, "gauge.pose", "input.image", "image")).toBe(
        "没有 input.image.image 这个输入",
    );
    expect(connectionError(graph, "gauge", "judge", "values")).toBe("gauge 不是端口");

    // gauge.pose 已经接了 locate.pose，改接 gauge2.pose：gauge2 不用 gauge 的输出，不成环，原来的线换掉。
    expect(connectionError(graph, "gauge2.pose", "gauge", "pose")).toBeNull();
    const chained = connect(content, "gauge2.pose", "gauge", "pose");
    expect(node(chained, "gauge").inputs).toEqual({ image: "input.image", pose: "gauge2.pose" });
    // 现在 gauge 依赖 gauge2，反过来连就成环。
    expect(connectionError(graphOf(chained), "gauge.pose", "gauge2", "pose")).toBe(
        "连上以后流程成环了",
    );

    const unplugged = disconnect(content, "gauge", "pose");
    expect(node(unplugged, "gauge").inputs).toEqual({ image: "input.image" });
    expect(disconnect(content, "gauge", "nope")).toBe(content);
    // 节点原来没有 inputs 字段也能接。
    const bare = { ...content, nodes: [{ id: "j", op: "judge.range" }] };
    expect(node(connect(bare, "x.m", "j", "values"), "j").inputs).toEqual({ values: "x.m" });

    // 插件没加载的算子不知道端口类型，不让连。
    const ghost = {
        ...content,
        nodes: [
            ...(content.nodes as Json[]),
            { id: "g", op: "test.ghost", inputs: { a: "judge.ok" } },
        ],
    };
    expect(connectionError(graphOf(ghost), "locate.pose", "g", "a")).toBe(
        "插件没加载，不知道端口的类型",
    );
});

test("参数：改了写进 params，恢复默认值从文件里删掉", () => {
    const content = sample();
    const changed = setParam(content, "gauge", "sigma", 1.5);
    expect(node(changed, "gauge").params).toEqual({ length: 80, sigma: 1.5 });
    expect(node(setParam(content, "locate", "angle", 10), "locate").params).toEqual({ angle: 10 });

    const reset = resetParam(changed, "gauge", "length");
    expect(node(reset, "gauge").params).toEqual({ sigma: 1.5 });
    // 删空了连 params 一起删，别的字段留着。
    const empty = resetParam(content, "gauge", "length");
    expect(node(empty, "gauge")).toEqual({
        id: "gauge",
        op: "measure.caliper",
        inputs: { image: "input.image", pose: "locate.pose" },
        ui: { x: 10, y: 20, color: "red" },
    });
    expect(resetParam(content, "gauge", "nope")).toBe(content);
});

test("流程输出：勾上、去掉；原来没写 outputs 的先写成全部输出端口", () => {
    const content = sample();
    const graph = graphOf(content);
    expect(flowOutputs(content, graph)).toEqual(["gauge.measurements", "judge.ok"]);
    expect(setFlowOutput(content, graph, "locate.pose", true).outputs).toEqual([
        "gauge.measurements",
        "judge.ok",
        "locate.pose",
    ]);
    expect(setFlowOutput(content, graph, "judge.ok", false).outputs).toEqual([
        "gauge.measurements",
    ]);
    expect(setFlowOutput(content, graph, "judge.ok", true)).toBe(content);

    const { outputs: _outputs, ...noOutputs } = content;
    const all = graphOf(noOutputs);
    const everything = [
        "locate.pose",
        "gauge.measurements",
        "gauge.pose",
        "gauge2.measurements",
        "gauge2.pose",
        "judge.ok",
    ];
    expect(flowOutputs(noOutputs, all)).toEqual(everything);
    expect(setFlowOutput(noOutputs, all, "gauge.pose", true)).toBe(noOutputs);
    expect(setFlowOutput(noOutputs, all, "gauge.pose", false).outputs).toEqual(
        everything.filter((k) => k !== "gauge.pose"),
    );
});

test("工件编号取自：选、不选；删节点、改名时跟着改", () => {
    const content = sample();
    const chosen = setPartIdFrom(content, "judge.ok");
    expect(chosen).toEqual({ ...content, part_id_from: "judge.ok" });
    expect(setPartIdFrom(chosen, "judge.ok")).toBe(chosen);
    expect(setPartIdFrom(chosen, null)).toEqual(content);
    expect(setPartIdFrom(content, null)).toBe(content);

    expect(removeNodes(chosen, ["judge"])).not.toHaveProperty("part_id_from");
    expect(removeNodes(chosen, ["gauge2"]).part_id_from).toBe("judge.ok");
    expect(renameNode(chosen, "judge", "check").part_id_from).toBe("check.ok");
    expect(renameNode(chosen, "gauge", "width").part_id_from).toBe("judge.ok");
    expect(renameNode(content, "judge", "check")).not.toHaveProperty("part_id_from");
    expect(editProblems({ ...content, part_id_from: 5 })).toEqual(["part_id_from 不是字符串"]);
});

test("位置：节点写进 ui，流程输入写进顶层 ui.inputs，ui 里别的键留着", () => {
    const content = sample();
    const positions = new Map([
        ["gauge", { x: 300.2, y: 40 }],
        ["locate", { x: 0, y: 0 }],
        ["input.image", { x: -280, y: 10.5 }],
        ["nope", { x: 1, y: 1 }],
    ]);
    const moved = setPositions(content, positions);
    expect(node(moved, "gauge").ui).toEqual({ x: 300, y: 40, color: "red" });
    expect(node(moved, "locate").ui).toEqual({ x: 0, y: 0 });
    expect(node(moved, "gauge2").ui).toBeUndefined();
    expect(moved.ui).toEqual({ zoom: 1, inputs: { image: { x: -280, y: 11 } } });

    // 只给还没有位置的写：gauge 原来有位置，不动。
    const filled = setPositions(content, positions, true);
    expect(node(filled, "gauge").ui).toEqual({ x: 10, y: 20, color: "red" });
    expect(node(filled, "locate").ui).toEqual({ x: 0, y: 0 });
    expect(filled.ui).toEqual({ zoom: 1, inputs: { image: { x: -280, y: 11 } } });
    const again = setPositions(filled, new Map([["input.image", { x: 5, y: 5 }]]), true);
    expect(again.ui).toEqual(filled.ui);

    // 顶层 ui 不是对象时换成对象；节点的 ui 不是对象时也换掉。
    const odd = { ...content, ui: "x", nodes: [{ id: "a", op: "judge.range", ui: 3 }] };
    const oddMoved = setPositions(
        odd,
        new Map([
            ["a", { x: 1, y: 2 }],
            ["input.image", { x: 3, y: 4 }],
        ]),
    );
    expect(node(oddMoved, "a").ui).toEqual({ x: 1, y: 2 });
    expect(oddMoved.ui).toEqual({ inputs: { image: { x: 3, y: 4 } } });
});

test("撤销、重做", () => {
    let h = startHistory("a");
    h = record(h, "b");
    h = record(h, "c");
    expect(record(h, "c")).toBe(h);
    h = undo(h);
    expect(h.present).toBe("b");
    h = undo(h);
    expect(h.present).toBe("a");
    expect(undo(h)).toBe(h);
    h = redo(h);
    expect(h.present).toBe("b");
    // 撤销以后改了一步，能重做的清掉。
    h = record(h, "d");
    expect(h).toEqual({ past: ["a", "b"], present: "d", future: [] });
    expect(redo(h)).toBe(h);

    let long = startHistory(0);
    for (let i = 1; i <= 250; i++) long = record(long, i);
    expect(long.past.length).toBe(200);
    expect(long.past[0]).toBe(50);

    // 连续带相同 mergeKey 的记录合成一步撤销；换键、插别的改动或撤销重做后另起一步。
    let m = startHistory("p0");
    m = record(m, "p1", "arrow:1");
    m = record(m, "p2", "arrow:1");
    m = record(m, "p3", "arrow:1");
    expect(m.past).toEqual(["p0"]);
    expect(m.present).toBe("p3");
    m = undo(m);
    expect(m.present).toBe("p0");
    m = redo(m);
    expect(m.present).toBe("p3");
    // 撤销重做后即使同键也新压一步；换键或无键也新压一步。
    m = record(m, "p4", "arrow:1");
    expect(m.past).toEqual(["p0", "p3"]);
    m = record(m, "p5");
    m = record(m, "p6", "arrow:1");
    expect(m.past).toEqual(["p0", "p3", "p4", "p5"]);
});

test("同步相机输入改草稿里的名称、线、输出和位置，原文件不动", () => {
    const content = {
        inputs: [
            { name: "a", type: "Image" },
            { name: "b", type: "Image" },
        ],
        nodes: [{ id: "op", inputs: { image: "input.a", extra: "input.b", more: "prev.out" } }],
        outputs: ["input.a", "op.result"],
        ui: { inputs: { a: { x: 3, y: 1 } } },
    };
    const next = alignInputs(
        content,
        ["b", "front"],
        [
            ["a", "top"],
            ["top", "front"],
        ],
    );
    expect(sameInputs(next, ["b", "front"])).toBe(true);
    expect(next).toMatchObject({
        nodes: [{ inputs: { image: "input.front", extra: "input.b", more: "prev.out" } }],
        outputs: ["input.front", "op.result"],
        ui: { inputs: { front: { x: 3, y: 1 } } },
    });
    expect(content.nodes[0]!.inputs.image).toBe("input.a");
    const replaced = alignInputs(content, ["a", "side"], [["b", null]]);
    expect(replaced.nodes).toEqual([{ id: "op", inputs: { image: "input.a", more: "prev.out" } }]);
    const reopened = alignInputs(content, ["a", "front"]);
    expect(reopened.nodes).toEqual([
        { id: "op", inputs: { image: "input.a", extra: "input.front", more: "prev.out" } },
    ]);
    const one = alignInputs(content, ["a"]);
    expect(one.nodes).toEqual([{ id: "op", inputs: { image: "input.a", more: "prev.out" } }]);
    expect(alignInputs(one, ["main", "side"])).toMatchObject({
        nodes: [{ inputs: { image: "input.main" } }],
    });
});
