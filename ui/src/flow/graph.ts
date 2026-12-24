// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 把流程文件和注册表合成要画的节点和连线：流程输入画成节点，端口按注册表给中文名和类型，
// 连线按节点 inputs 里的来源键。插件没加载的算子照样画出来（标红），端口按别处引用推出来。

import type { OperatorInfo } from "../api/types";
import { type FlowSpec, splitSourceKey, type XY } from "./flowFile";
import { typeLabel } from "./portTypes";

export interface PortView {
    name: string;
    label: string;
    // 不知道（算子没加载）时为 null。
    type: string | null;
    // 输出端口：是不是流程输出。
    flowOutput: boolean;
    // 输入端口的问题：没接、来源不存在、算子没有这个输入。
    problem: string | null;
}

export interface NodeView {
    // 节点 ID；流程输入是 input.<名称>（节点 ID 里不能有点，不会重名）。
    id: string;
    kind: "input" | "operator";
    // 算子名；流程输入为空字符串。
    op: string;
    // 算子的中文名，没有时是算子名；流程输入是“相机图像”或“流程输入”。
    title: string;
    // 节点 ID；流程输入是输入的名称。
    subtitle: string;
    // 悬停在标题上显示的说明。
    tooltip: string;
    // 注册表里没有这个算子。
    missing: boolean;
    sideEffects: boolean;
    inputs: PortView[];
    outputs: PortView[];
    // 文件里写的位置，没写时为 null。
    position: XY | null;
}

export interface EdgeView {
    // <来源键>-><节点ID>.<端口名>，每个输入端口只接一条线，所以不会重。
    id: string;
    source: string;
    sourceHandle: string;
    target: string;
    targetHandle: string;
    // 连线按它上色：来源端口的类型，不知道时用目标端口的，两头都不知道时为 null。
    type: string | null;
    // 两端类型都知道而且不一样。
    mismatch: boolean;
}

export interface FlowGraph {
    nodes: NodeView[];
    edges: EdgeView[];
    // 流程输出、“工件编号取自”里写了、但没有这个端口的，或者类型不对的。
    problems: string[];
}

export const MISSING_OPERATOR_TEXT = "注册表里没有这个算子：插件没加载，或者算子名写错了";

// 文字输出（读码、OCR 的“内容”）的端口类型，工件编号只能取自它。
const TEXT_TYPE = "std::string";

// 能当工件编号的输出，按画出来的顺序。
export function textOutputs(graph: FlowGraph): { key: string; label: string }[] {
    return graph.nodes
        .filter((n) => n.kind === "operator")
        .flatMap((n) =>
            n.outputs
                .filter((p) => p.type === TEXT_TYPE)
                .map((p) => ({
                    key: `${n.id}.${p.name}`,
                    label: `${n.title} ${n.id}：${p.label}`,
                })),
        );
}

export function inputNodeId(name: string): string {
    return `input.${name}`;
}

export function buildGraph(
    flow: FlowSpec,
    operators: ReadonlyMap<string, OperatorInfo>,
): FlowGraph {
    const outputSet = flow.outputs === null ? null : new Set(flow.outputs);
    const isFlowOutput = (node: string, port: string) =>
        outputSet === null || outputSet.has(`${node}.${port}`);

    // 插件没加载的算子不知道有哪些输出端口：按别的节点和流程输出引用到的推出来。
    const referenced = new Map<string, string[]>();
    const addReference = (key: string) => {
        const ref = splitSourceKey(key);
        if (ref === null || ref.node === "input") return;
        const list = referenced.get(ref.node) ?? [];
        if (!list.includes(ref.port)) list.push(ref.port);
        referenced.set(ref.node, list);
    };
    for (const n of flow.nodes) for (const [, source] of n.inputs) addReference(source);
    for (const o of flow.outputs ?? []) addReference(o);
    if (flow.partIdFrom !== null) addReference(flow.partIdFrom);

    const nodes: NodeView[] = flow.inputs.map((input) => ({
        id: inputNodeId(input.name),
        kind: "input",
        op: "",
        title: input.type === "Image" ? "相机图像" : "流程输入",
        subtitle: input.name,
        tooltip: `流程输入 ${input.name}，类型 ${input.type}`,
        missing: false,
        sideEffects: false,
        inputs: [],
        outputs: [
            {
                name: input.name,
                label: typeLabel(input.type),
                type: input.type,
                flowOutput: false,
                problem: null,
            },
        ],
        position: input.position,
    }));

    for (const n of flow.nodes) {
        const info = operators.get(n.op);
        const outputs: PortView[] = (
            info?.outputs.map((p) => ({ name: p.name, label: p.label || p.name, type: p.type })) ??
            (referenced.get(n.id) ?? []).map((name) => ({ name, label: name, type: null }))
        ).map((p) => ({ ...p, flowOutput: isFlowOutput(n.id, p.name), problem: null }));
        const inputs: PortView[] = (info?.inputs ?? []).map((p) => ({
            name: p.name,
            label: p.label || p.name,
            type: p.type,
            flowOutput: false,
            problem: null,
        }));
        for (const [port] of n.inputs) {
            if (inputs.some((p) => p.name === port)) continue;
            inputs.push({
                name: port,
                label: port,
                type: null,
                flowOutput: false,
                problem: info === undefined ? null : "算子没有这个输入",
            });
        }
        nodes.push({
            id: n.id,
            kind: "operator",
            op: n.op,
            title: info === undefined ? n.op : info.label || n.op,
            subtitle: n.id,
            tooltip:
                info === undefined
                    ? `${n.op}\n${MISSING_OPERATOR_TEXT}`
                    : `${n.op}\n${info.summary}`,
            missing: info === undefined,
            sideEffects: info?.side_effects ?? false,
            inputs,
            outputs,
            position: n.position,
        });
    }

    const byId = new Map(nodes.map((n) => [n.id, n]));
    const edges: EdgeView[] = [];
    for (const n of flow.nodes) {
        const target = byId.get(n.id);
        if (target === undefined) continue;
        const sources = new Map(n.inputs);
        for (const port of target.inputs) {
            const key = sources.get(port.name);
            if (key === undefined) {
                port.problem ??= "没接";
                continue;
            }
            const ref = splitSourceKey(key);
            const sourceNode =
                ref === null
                    ? undefined
                    : byId.get(ref.node === "input" ? inputNodeId(ref.port) : ref.node);
            const sourcePort = sourceNode?.outputs.find((p) => p.name === ref?.port);
            if (ref === null || sourceNode === undefined || sourcePort === undefined) {
                port.problem = `连到的 ${key} 不存在`;
                continue;
            }
            edges.push({
                id: `${key}->${n.id}.${port.name}`,
                source: sourceNode.id,
                sourceHandle: sourcePort.name,
                target: n.id,
                targetHandle: port.name,
                type: sourcePort.type ?? port.type,
                mismatch:
                    sourcePort.type !== null && port.type !== null && sourcePort.type !== port.type,
            });
        }
    }

    const problems: string[] = [];
    for (const o of flow.outputs ?? []) {
        const ref = splitSourceKey(o);
        const node = ref === null ? undefined : byId.get(ref.node);
        if (node === undefined || !node.outputs.some((p) => p.name === ref?.port)) {
            problems.push(`流程输出 ${o} 不存在`);
        }
    }
    if (flow.partIdFrom !== null) {
        const ref = splitSourceKey(flow.partIdFrom);
        const port =
            ref === null ? undefined : byId.get(ref.node)?.outputs.find((p) => p.name === ref.port);
        if (port === undefined) {
            problems.push(`“工件编号取自”的 ${flow.partIdFrom} 不存在`);
        } else if (port.type !== null && port.type !== TEXT_TYPE) {
            problems.push(`“工件编号取自”的 ${flow.partIdFrom} 不是文字（${port.type}）`);
        }
    }
    return { nodes, edges, problems };
}
