// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 保存前在界面上查流程（规则同服务加载流程）。

import { expect, test } from "@playwright/test";
import type { OperatorInfo, ParamInfo, PortInfo } from "../../src/api/types";
import { flowProblems, flowWarnings } from "../../src/flow/check";
import { parseFlow } from "../../src/flow/flowFile";
import { buildGraph } from "../../src/flow/graph";

function port(name: string, type: string, label = ""): PortInfo {
    return { name, type, label };
}

const LENGTH: ParamInfo = {
    name: "length",
    label: "长度",
    description: "",
    type: "double",
    default: 100,
    min: 3,
    max: 1000,
    unit: "px",
    choices: [],
    advanced: false,
};

function operator(
    name: string,
    inputs: PortInfo[],
    outputs: PortInfo[],
    params: ParamInfo[] = [],
): OperatorInfo {
    return {
        name,
        label: "",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "",
        side_effects: false,
        inputs,
        outputs,
        params,
    };
}

const OPERATORS = new Map(
    [
        operator("locate", [port("image", "Image", "图像")], [port("pose", "Pose2D")]),
        operator(
            "caliper",
            [port("image", "Image", "图像"), port("pose", "Pose2D", "参考位姿")],
            [port("values", "std::vector<Measurement>")],
            [LENGTH],
        ),
    ].map((o) => [o.name, o]),
);

type Json = Record<string, unknown>;

function check(nodes: unknown[], extra: Json = {}) {
    const content: Json = {
        format: "openinspect.flow",
        version: 1,
        inputs: [{ name: "image", type: "Image" }],
        nodes,
        ...extra,
    };
    const parsed = parseFlow(content);
    if (!parsed.ok) throw new Error(parsed.error);
    return flowProblems(content, buildGraph(parsed.flow, OPERATORS), OPERATORS);
}

const LOCATE = { id: "a", op: "locate", inputs: { image: "input.image" } };

test("没有问题；没有节点、节点 ID 重复不行", () => {
    expect(
        check([
            LOCATE,
            { id: "b", op: "caliper", inputs: { image: "input.image", pose: "a.pose" } },
        ]),
    ).toEqual([]);
    expect(check([])).toEqual([{ node: null, text: "流程里至少要有一个节点" }]);
    expect(check([LOCATE, LOCATE])).toEqual([{ node: "a", text: "有 2 个节点都叫 a" }]);
});

test("算子不在、输入没接、来源不在、类型不对、参数不对、流程输出不在", () => {
    expect(
        check(
            [
                LOCATE,
                {
                    id: "b",
                    op: "caliper",
                    inputs: { image: "a.pose", pose: "x.pose", extra: "a.pose" },
                    params: { length: 1, legacy: true },
                },
                { id: "c", op: "caliper", inputs: { pose: "a.pose" }, params: { length: "长" } },
                { id: "d", op: "ghost", inputs: {} },
            ],
            { outputs: ["a.pose", "a.nothing"] },
        ),
    ).toEqual([
        { node: "b", text: "节点 b 的输入“参考位姿”：连到的 x.pose 不存在" },
        { node: "b", text: "节点 b 的输入“extra”：算子没有这个输入" },
        { node: "b", text: "节点 b 的输入“图像”：类型对不上，a.pose 是 Pose2D，这里要 Image" },
        { node: "b", text: "节点 b 的参数“长度”：超出范围 3 ~ 1000" },
        { node: "b", text: "节点 b 有算子没有的参数：legacy" },
        { node: "c", text: "节点 c 的输入“图像”：没接" },
        { node: "c", text: "节点 c 的参数“长度”：要是数字" },
        { node: "d", text: "节点 d：注册表里没有算子 ghost（插件没加载，或者算子名写错了）" },
        { node: null, text: "流程输出 a.nothing 不存在" },
    ]);
});

test("成环：列出环上和接在环后面的节点", () => {
    expect(
        check([
            { id: "a", op: "caliper", inputs: { image: "input.image", pose: "b.pose" } },
            { id: "b", op: "locate", inputs: { image: "input.image" } },
            { id: "c", op: "caliper", inputs: { image: "input.image", pose: "d.pose" } },
        ]),
    ).toEqual([{ node: "c", text: "节点 c 的输入“参考位姿”：连到的 d.pose 不存在" }]);

    const looped = check([
        { id: "a", op: "caliper", inputs: { image: "input.image", pose: "b.values" } },
        { id: "b", op: "caliper", inputs: { image: "input.image", pose: "a.values" } },
        { id: "c", op: "caliper", inputs: { image: "input.image", pose: "b.values" } },
    ]);
    expect(looped.at(-1)).toEqual({
        node: "a",
        text: "这些节点连成了环（或者接在环后面）：a、b、c",
    });
});

test("C1 提醒：对外输出节点用到未勾进流程输出的端口时提示，不放进阻塞问题", () => {
    const plcOp: OperatorInfo = {
        ...operator("io.modbus_tcp", [port("values", "std::vector<Measurement>")], []),
        side_effects: true,
    };
    const ops = new Map([...OPERATORS, [plcOp.name, plcOp]]);
    const content: Json = {
        format: "openinspect.flow",
        version: 1,
        inputs: [{ name: "image", type: "Image" }],
        nodes: [
            LOCATE,
            { id: "calA", op: "caliper", inputs: { image: "input.image", pose: "a.pose" } },
            { id: "calB", op: "caliper", inputs: { image: "input.image", pose: "a.pose" } },
            { id: "plc", op: "io.modbus_tcp", inputs: { values: "calB.values" } },
        ],
        outputs: ["calA.values"],
    };
    const parsed = parseFlow(content);
    if (!parsed.ok) throw new Error(parsed.error);
    const graph = buildGraph(parsed.flow, ops);
    expect(flowProblems(content, graph, ops)).toEqual([]);
    expect(flowWarnings(content, graph)).toEqual([
        {
            node: "plc",
            text: "PLC 节点 plc 用到的 calB.values 没勾进流程输出，运行画面的总判定不算它",
        },
    ]);

    // 勾进流程输出，或不写 outputs（默认全部输出）：不再提醒。
    const checked = { ...content, outputs: ["calA.values", "calB.values"] };
    const parsedChecked = parseFlow(checked);
    if (!parsedChecked.ok) throw new Error(parsedChecked.error);
    expect(flowWarnings(checked, buildGraph(parsedChecked.flow, ops))).toEqual([]);

    const { outputs: _omitted, ...allOutputs } = content;
    const parsedAll = parseFlow(allOutputs);
    if (!parsedAll.ok) throw new Error(parsedAll.error);
    expect(flowWarnings(allOutputs, buildGraph(parsedAll.flow, ops))).toEqual([]);
});
