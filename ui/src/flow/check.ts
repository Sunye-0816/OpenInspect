// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 保存前在界面上把流程查一遍，规则同服务加载流程（core/src/flow.cpp）：至少一个节点、节点 ID 不重复、算子在
// 注册表里、每个输入都接了线而且来源在、两端类型相同、不成环、参数的类型和范围对、没有算子没有的参数、流程输出
// 都在。能对应到节点的问题带上节点 ID，界面上点一下选中它。流程的输入和相机对不对得上在
// matchCameras.ts 里看，保存时服务再查一遍。

import type { OperatorInfo } from "../api/types";
import { flowOutputs, nodeIds } from "./edit";
import type { FlowGraph } from "./graph";
import { paramState, unknownParams } from "./params";

type Json = Record<string, unknown>;

export interface FlowProblem {
    // 有问题的节点；说的是整个流程时为 null。
    node: string | null;
    text: string;
}

// 在环上或者接在环后面的节点（拓扑排序排不完的），按画出来的顺序；没有环时为空数组。
function cycleNodes(graph: FlowGraph): string[] {
    const indegree = new Map<string, number>(graph.nodes.map((n) => [n.id, 0]));
    const next = new Map<string, string[]>();
    for (const e of graph.edges) {
        indegree.set(e.target, (indegree.get(e.target) ?? 0) + 1);
        next.set(e.source, [...(next.get(e.source) ?? []), e.target]);
    }
    const ready = [...indegree].filter(([, d]) => d === 0).map(([id]) => id);
    while (ready.length > 0) {
        const id = ready.pop() as string;
        for (const target of next.get(id) ?? []) {
            const d = (indegree.get(target) ?? 0) - 1;
            indegree.set(target, d);
            if (d === 0) ready.push(target);
        }
    }
    return graph.nodes.filter((n) => (indegree.get(n.id) ?? 0) > 0).map((n) => n.id);
}

export function flowProblems(
    content: Json,
    graph: FlowGraph,
    operators: ReadonlyMap<string, OperatorInfo>,
): FlowProblem[] {
    const problems: FlowProblem[] = [];
    const add = (node: string | null, text: string) => problems.push({ node, text });
    const nodes = graph.nodes.filter((n) => n.kind === "operator");
    if (nodes.length === 0) add(null, "流程里至少要有一个节点");

    const counts = new Map<string, number>();
    for (const id of nodeIds(content)) counts.set(id, (counts.get(id) ?? 0) + 1);
    for (const [id, n] of counts) if (n > 1) add(id, `有 ${n} 个节点都叫 ${id}`);

    const byId = new Map(graph.nodes.map((n) => [n.id, n]));
    for (const view of nodes) {
        const info = operators.get(view.op);
        if (info === undefined) {
            add(
                view.id,
                `节点 ${view.id}：注册表里没有算子 ${view.op}（插件没加载，或者算子名写错了）`,
            );
            continue;
        }
        for (const port of view.inputs) {
            if (port.problem !== null) {
                add(view.id, `节点 ${view.id} 的输入“${port.label}”：${port.problem}`);
            }
        }
        for (const e of graph.edges) {
            if (e.target !== view.id || !e.mismatch) continue;
            const port = view.inputs.find((p) => p.name === e.targetHandle);
            const source = byId.get(e.source);
            const from = source?.outputs.find((p) => p.name === e.sourceHandle);
            const key = source?.kind === "input" ? e.source : `${e.source}.${e.sourceHandle}`;
            add(
                view.id,
                `节点 ${view.id} 的输入“${port?.label ?? e.targetHandle}”：类型对不上，${key} 是 ` +
                    `${from?.type ?? "?"}，这里要 ${port?.type ?? "?"}`,
            );
        }
        for (const def of info.params) {
            const problem = paramState(content, view.id, def).problem;
            if (problem !== null) {
                add(view.id, `节点 ${view.id} 的参数“${def.label || def.name}”：${problem}`);
            }
        }
        const unknown = unknownParams(content, view.id, info);
        if (unknown.length > 0) {
            add(view.id, `节点 ${view.id} 有算子没有的参数：${unknown.join("、")}`);
        }
    }

    const cycle = cycleNodes(graph);
    if (cycle.length > 0) {
        add(cycle[0] ?? null, `这些节点连成了环（或者接在环后面）：${cycle.join("、")}`);
    }
    for (const text of graph.problems) add(null, text);
    return problems;
}

// 不挡保存的提醒：运行画面总判定和 PLC 各自独立。带 side_effects 的节点（如输出到 PLC）
// 连着的上游算子输出若没勾进流程输出，提示操作员运行画面的总判定不算它。
export function flowWarnings(content: Json, graph: FlowGraph): FlowProblem[] {
    const outputs = new Set(flowOutputs(content, graph));
    const warnings: FlowProblem[] = [];
    for (const view of graph.nodes) {
        if (view.kind !== "operator" || !view.sideEffects) continue;
        const seen = new Set<string>();
        for (const e of graph.edges) {
            if (e.target !== view.id || e.source.startsWith("input.")) continue;
            const key = `${e.source}.${e.sourceHandle}`;
            if (outputs.has(key) || seen.has(key)) continue;
            seen.add(key);
            warnings.push({
                node: view.id,
                text: `PLC 节点 ${view.id} 用到的 ${key} 没勾进流程输出，运行画面的总判定不算它`,
            });
        }
    }
    return warnings;
}
