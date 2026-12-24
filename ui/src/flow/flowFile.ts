// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程文件（ARCHITECTURE.md 的“流程 JSON”）和工位文件里界面要用的部分。服务给的 content 是文件原样，
// 可能是手改坏的：这里不信它，认不出的地方跳过并记进 problems，能画多少画多少。

export interface XY {
    x: number;
    y: number;
}

export interface FlowInputSpec {
    name: string;
    type: string;
    // 界面存的位置：流程输入的条目里不能多写键，所以放在顶层 ui.inputs.<名称>。
    position: XY | null;
}

export interface FlowNodeSpec {
    id: string;
    op: string;
    // 输入端口 → 来源键（<节点ID>.<端口名> 或 input.<名称>），顺序同文件。
    inputs: [string, string][];
    // 节点 ui 里的 x、y。
    position: XY | null;
}

export interface FlowSpec {
    name: string;
    inputs: FlowInputSpec[];
    nodes: FlowNodeSpec[];
    // 流程输出（<节点ID>.<端口名>）；没写时为 null，表示全部节点的全部输出端口。
    outputs: string[] | null;
    // 工件编号取自哪个输出（<节点ID>.<端口名>），不从图上读时为 null。
    partIdFrom: string | null;
    // 跳过了的地方，给人看。
    problems: string[];
}

export type ParsedFlow = { ok: true; flow: FlowSpec } | { ok: false; error: string };

function isRecord(v: unknown): v is Record<string, unknown> {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

function position(ui: unknown): XY | null {
    if (!isRecord(ui)) return null;
    const { x, y } = ui;
    if (typeof x !== "number" || typeof y !== "number") return null;
    return Number.isFinite(x) && Number.isFinite(y) ? { x, y } : null;
}

// 工件编号取自哪个输出；没写、写成空字符串时为 null（同服务）。
export function partIdFrom(content: Record<string, unknown>): string | null {
    const from = content.part_id_from;
    return typeof from === "string" && from !== "" ? from : null;
}

export function parseFlow(content: unknown): ParsedFlow {
    if (!isRecord(content)) return { ok: false, error: "流程文件的内容不是 JSON 对象" };
    if (!Array.isArray(content.nodes)) return { ok: false, error: "流程文件里没有 nodes 数组" };
    const problems: string[] = [];
    const ui = isRecord(content.ui) ? content.ui : {};
    const inputPositions = isRecord(ui.inputs) ? ui.inputs : {};

    const inputs: FlowInputSpec[] = [];
    if (content.inputs !== undefined && !Array.isArray(content.inputs)) {
        problems.push("inputs 不是数组，没画流程输入");
    }
    (Array.isArray(content.inputs) ? content.inputs : []).forEach((item: unknown, i) => {
        if (!isRecord(item) || typeof item.name !== "string" || typeof item.type !== "string") {
            problems.push(`第 ${i + 1} 个流程输入没有 name 或 type，没画`);
            return;
        }
        const name = item.name;
        if (inputs.some((x) => x.name === name)) {
            problems.push(`流程输入 ${name} 重复，只画了第一个`);
            return;
        }
        inputs.push({ name, type: item.type, position: position(inputPositions[name]) });
    });

    const nodes: FlowNodeSpec[] = [];
    content.nodes.forEach((item: unknown, i) => {
        if (!isRecord(item) || typeof item.id !== "string" || typeof item.op !== "string") {
            problems.push(`第 ${i + 1} 个节点没有 id 或 op，没画`);
            return;
        }
        const id = item.id;
        if (nodes.some((n) => n.id === id)) {
            problems.push(`节点 ID ${id} 重复，只画了第一个`);
            return;
        }
        const links: [string, string][] = [];
        if (isRecord(item.inputs)) {
            for (const [port, source] of Object.entries(item.inputs)) {
                if (typeof source === "string") links.push([port, source]);
                else problems.push(`节点 ${id} 的输入 ${port} 不是字符串，没画这条线`);
            }
        }
        nodes.push({ id, op: item.op, inputs: links, position: position(item.ui) });
    });

    let outputs: string[] | null = null;
    if (Array.isArray(content.outputs)) {
        outputs = content.outputs.filter((o: unknown): o is string => typeof o === "string");
    }
    const name = typeof content.name === "string" ? content.name : "";
    return {
        ok: true,
        flow: { name, inputs, nodes, outputs, partIdFrom: partIdFrom(content), problems },
    };
}

// 工位文件里的工位 ID，顺序同文件。
export function stationIds(content: unknown): string[] {
    if (!isRecord(content) || !Array.isArray(content.stations)) return [];
    const ids: string[] = [];
    for (const s of content.stations as unknown[]) {
        if (isRecord(s) && typeof s.id === "string" && !ids.includes(s.id)) ids.push(s.id);
    }
    return ids;
}

// 工位文件里这个工位的相机各自把图放进流程的哪个输入（相机的 input，默认 image），顺序同文件，去掉重复的。
export function cameraInputs(content: unknown, station: string): string[] {
    if (!isRecord(content) || !Array.isArray(content.stations)) return [];
    const entry = (content.stations as unknown[]).find((s) => isRecord(s) && s.id === station);
    if (!isRecord(entry) || !Array.isArray(entry.cameras)) return [];
    const names: string[] = [];
    for (const c of entry.cameras as unknown[]) {
        if (!isRecord(c)) continue;
        const name = typeof c.input === "string" ? c.input : "image";
        if (!names.includes(name)) names.push(name);
    }
    return names;
}

// 新建的流程：输入按工位的相机，类型都是 Image（服务保存时查这个）；还没有节点。没写 outputs：放进来的
// 节点的输出端口都是流程输出。
export function newFlowContent(inputs: readonly string[]): Record<string, unknown> {
    return {
        format: "openinspect.flow",
        version: 1,
        inputs: inputs.map((name) => ({ name, type: "Image" })),
        nodes: [],
    };
}

// 来源键拆成节点和端口：input.<名称> 的节点是 "input"。没有点的不是来源键。
export function splitSourceKey(key: string): { node: string; port: string } | null {
    const dot = key.indexOf(".");
    if (dot <= 0 || dot === key.length - 1) return null;
    return { node: key.slice(0, dot), port: key.slice(dot + 1) };
}
