// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 改流程（任务 024 第 6 步）：每个操作拿流程文件的内容（GET 流程给的 content），返回改好的新内容，原来的
// 不动，撤销、重做存的就是这些内容。只动改到的地方，文件里界面不认识的字段原样留着。
// 规则同服务加载流程（core/src/flow.cpp）：节点 ID 是字母、数字、下划线，不以数字开头，input 留给流程输入；
// 连线两端类型相同，每个输入端口只接一条线，不能成环。

import { parseFlow, partIdFrom, splitSourceKey, type XY } from "./flowFile";
import type { FlowGraph } from "./graph";

type Json = Record<string, unknown>;

function isRecord(v: unknown): v is Json {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

// 流程输入的节点 ID 前缀，同 graph.ts 的 inputNodeId。
const INPUT_PREFIX = "input.";

// 递归找超过 2^53 的整数：JSON.parse 读进来已经丢了精度，保存回去会悄悄改掉文件里的值。
function walkUnsafeInts(value: unknown, where: string, out: string[]): void {
    if (typeof value === "number") {
        if (Number.isInteger(value) && !Number.isSafeInteger(value)) {
            out.push(
                `${where} 是超过 2^53 的整数，浏览器读不准，在这里保存会改掉它的值。要改这个流程，请直接改文件。`,
            );
        }
        return;
    }
    if (Array.isArray(value)) {
        for (let i = 0; i < value.length; i++) walkUnsafeInts(value[i], `${where}[${i}]`, out);
        return;
    }
    if (isRecord(value)) {
        for (const [k, v] of Object.entries(value)) {
            walkUnsafeInts(v, where === "" ? k : `${where}.${k}`, out);
        }
    }
}

function collectUnsafeInts(root: Json, out: string[]): void {
    for (const [key, value] of Object.entries(root)) {
        if (key === "nodes" && Array.isArray(value)) {
            for (let i = 0; i < value.length; i++) {
                const node = value[i];
                if (!isRecord(node)) {
                    walkUnsafeInts(node, `nodes[${i}]`, out);
                    continue;
                }
                const id = typeof node.id === "string" && node.id !== "" ? node.id : null;
                for (const [k, v] of Object.entries(node)) {
                    if (k === "params" && id !== null && isRecord(v)) {
                        for (const [pk, pv] of Object.entries(v)) {
                            walkUnsafeInts(pv, `节点 ${id} 的参数 ${pk}`, out);
                        }
                    } else {
                        walkUnsafeInts(v, `nodes[${i}].${k}`, out);
                    }
                }
            }
            continue;
        }
        walkUnsafeInts(value, key, out);
    }
}

// 界面改不了的流程文件：结构认不全或含超过 2^53 的整数时改了可能丢东西，要先手工改好。返回原因，能改时为空数组。
export function editProblems(content: unknown): string[] {
    const parsed = parseFlow(content);
    if (!parsed.ok) return [parsed.error];
    const problems = [...parsed.flow.problems];
    const root = content as Json;
    if (
        root.outputs !== undefined &&
        !(Array.isArray(root.outputs) && root.outputs.every((o) => typeof o === "string"))
    ) {
        problems.push("outputs 不是字符串数组");
    }
    if (root.part_id_from !== undefined && typeof root.part_id_from !== "string") {
        problems.push("part_id_from 不是字符串");
    }
    for (const node of root.nodes as unknown[]) {
        if (!isRecord(node) || typeof node.id !== "string") continue;
        if (node.inputs !== undefined && !isRecord(node.inputs)) {
            problems.push(`节点 ${node.id} 的 inputs 不是对象`);
        }
        if (node.params !== undefined && !isRecord(node.params)) {
            problems.push(`节点 ${node.id} 的 params 不是对象`);
        }
    }
    collectUnsafeInts(root, problems);
    return problems;
}

function nodesOf(content: Json): Json[] {
    return (content.nodes as unknown[]).filter(isRecord);
}

// 改节点，没改的节点还是原来的对象；一个都没改时返回原来的内容（撤销记录里不多一步）。
function mapNodes(content: Json, f: (node: Json) => Json): Json {
    const before = content.nodes as unknown[];
    const nodes = before.map((n) => (isRecord(n) ? f(n) : n));
    return nodes.every((n, i) => n === before[i]) ? content : { ...content, nodes };
}

function updateNode(content: Json, id: string, f: (node: Json) => Json): Json {
    return mapNodes(content, (n) => (n.id === id ? f(n) : n));
}

export function nodeIds(content: Json): string[] {
    return nodesOf(content)
        .map((n) => n.id)
        .filter((id): id is string => typeof id === "string");
}

const ID_PATTERN = /^[A-Za-z_][A-Za-z0-9_]*$/;

// 节点 ID 不能用时说明原因；current 是改名前的 ID（不算和自己重名）。
export function nodeIdError(content: Json, id: string, current?: string): string | null {
    if (id === "") return "节点 ID 不能空着";
    if (!ID_PATTERN.test(id)) return "节点 ID 只能用字母、数字和下划线，不能以数字开头";
    if (id === "input") return "input 留给流程输入，换一个";
    if (id !== current && nodeIds(content).includes(id)) return `已经有节点叫 ${id} 了`;
    return null;
}

// 新节点的 ID：算子名最后一段（measure.caliper → caliper），重了就加 _2、_3……
export function suggestNodeId(content: Json, op: string): string {
    let base = (op.split(".").pop() ?? "").replace(/[^A-Za-z0-9_]/g, "_");
    if (base === "" || base === "input") base = "node";
    if (/^[0-9]/.test(base)) base = `n_${base}`;
    const taken = new Set(nodeIds(content));
    if (!taken.has(base)) return base;
    for (let i = 2; ; i++) {
        const id = `${base}_${i}`;
        if (!taken.has(id)) return id;
    }
}

function roundXY(p: XY): XY {
    return { x: Math.round(p.x), y: Math.round(p.y) };
}

// 节点的 ui 里写上位置，ui 里别的键留着。
function withPosition(ui: unknown, p: XY): Json {
    return { ...(isRecord(ui) ? ui : {}), ...roundXY(p) };
}

// 加一个节点，参数全用默认值（不写 params），输入都没接。
export function addNode(content: Json, op: string, at: XY): { content: Json; id: string } {
    const id = suggestNodeId(content, op);
    const node: Json = { id, op, inputs: {}, ui: withPosition(undefined, at) };
    return { content: { ...content, nodes: [...(content.nodes as unknown[]), node] }, id };
}

// 删节点：别的节点连到它们的输入断开，流程输出里去掉它们的端口；工件编号取自它们的，改成不从图上读。
export function removeNodes(content: Json, ids: readonly string[]): Json {
    if (ids.length === 0) return content;
    const removed = new Set(ids);
    const fromRemoved = (key: unknown) => {
        if (typeof key !== "string") return false;
        const source = splitSourceKey(key);
        return source !== null && removed.has(source.node);
    };
    let next: Json = {
        ...content,
        nodes: (content.nodes as unknown[]).filter(
            (n) => !(isRecord(n) && typeof n.id === "string" && removed.has(n.id)),
        ),
    };
    next = mapNodes(next, (n) => {
        if (!isRecord(n.inputs) || !Object.values(n.inputs).some(fromRemoved)) return n;
        return {
            ...n,
            inputs: Object.fromEntries(Object.entries(n.inputs).filter(([, k]) => !fromRemoved(k))),
        };
    });
    if (Array.isArray(next.outputs) && next.outputs.some(fromRemoved)) {
        next = { ...next, outputs: next.outputs.filter((o) => !fromRemoved(o)) };
    }
    if (fromRemoved(next.part_id_from)) next = setPartIdFrom(next, null);
    return next;
}

// 节点改名：别的节点连到它的输入、流程输出、工件编号取自跟着改。新 ID 先用 nodeIdError 查过。
export function renameNode(content: Json, from: string, to: string): Json {
    if (from === to) return content;
    const rename = (key: unknown): unknown => {
        if (typeof key !== "string") return key;
        const source = splitSourceKey(key);
        return source !== null && source.node === from ? `${to}.${source.port}` : key;
    };
    let next = mapNodes(content, (n) => {
        let node = n.id === from ? { ...n, id: to } : n;
        if (isRecord(node.inputs) && Object.values(node.inputs).some((k) => rename(k) !== k)) {
            node = {
                ...node,
                inputs: Object.fromEntries(
                    Object.entries(node.inputs).map(([port, k]) => [port, rename(k)]),
                ),
            };
        }
        return node;
    });
    if (Array.isArray(next.outputs) && next.outputs.some((o) => rename(o) !== o)) {
        next = { ...next, outputs: next.outputs.map(rename) };
    }
    if (rename(next.part_id_from) !== next.part_id_from) {
        next = { ...next, part_id_from: rename(next.part_id_from) };
    }
    return next;
}

// 连线不能连时说明原因（用画出来的图查：端口类型按注册表）。连到已经接了线的输入时换掉原来那条。
export function connectionError(
    graph: FlowGraph,
    sourceKey: string,
    target: string,
    port: string,
): string | null {
    const source = splitSourceKey(sourceKey);
    if (source === null) return `${sourceKey} 不是端口`;
    const sourceNodeId = source.node === "input" ? sourceKey : source.node;
    const from = graph.nodes.find((n) => n.id === sourceNodeId);
    const fromPort = from?.outputs.find((p) => p.name === source.port);
    const to = graph.nodes.find((n) => n.id === target && n.kind === "operator");
    const toPort = to?.inputs.find((p) => p.name === port);
    if (from === undefined || fromPort === undefined) return `没有 ${sourceKey} 这个输出`;
    if (to === undefined || toPort === undefined) return `没有 ${target}.${port} 这个输入`;
    if (fromPort.type === null || toPort.type === null) return "插件没加载，不知道端口的类型";
    if (fromPort.type !== toPort.type) {
        return `类型对不上：${sourceKey} 是 ${fromPort.type}，${target}.${port} 要 ${toPort.type}`;
    }
    if (from.kind === "operator" && dependsOn(graph, from.id, target)) {
        return "连上以后流程成环了";
    }
    return null;
}

// node 是否（间接）用到 other 的输出，或者就是 other。
function dependsOn(graph: FlowGraph, node: string, other: string): boolean {
    const sources = new Map<string, string[]>();
    for (const e of graph.edges)
        sources.set(e.target, [...(sources.get(e.target) ?? []), e.source]);
    const seen = new Set<string>();
    const stack = [node];
    while (stack.length > 0) {
        const id = stack.pop() as string;
        if (id === other) return true;
        if (seen.has(id)) continue;
        seen.add(id);
        stack.push(...(sources.get(id) ?? []));
    }
    return false;
}

// 接线：target 的输入 port 接到 sourceKey，原来接的线换掉。先用 connectionError 查过。
export function connect(content: Json, sourceKey: string, target: string, port: string): Json {
    return updateNode(content, target, (n) => ({
        ...n,
        inputs: { ...(isRecord(n.inputs) ? n.inputs : {}), [port]: sourceKey },
    }));
}

export function disconnect(content: Json, target: string, port: string): Json {
    return updateNode(content, target, (n) => {
        if (!isRecord(n.inputs) || !(port in n.inputs)) return n;
        const { [port]: _removed, ...inputs } = n.inputs;
        return { ...n, inputs };
    });
}

export function setParam(content: Json, node: string, name: string, value: unknown): Json {
    return updateNode(content, node, (n) => ({
        ...n,
        params: { ...(isRecord(n.params) ? n.params : {}), [name]: value },
    }));
}

// 恢复默认值：文件里删掉这个参数，删空了连 params 一起删。
export function resetParam(content: Json, node: string, name: string): Json {
    return updateNode(content, node, (n) => {
        if (!isRecord(n.params) || !(name in n.params)) return n;
        const { [name]: _removed, ...params } = n.params;
        if (Object.keys(params).length > 0) return { ...n, params };
        const { params: _empty, ...rest } = n;
        return rest;
    });
}

// 现在算流程输出的端口：没写 outputs 时是全部节点的全部输出端口。
export function flowOutputs(content: Json, graph: FlowGraph): string[] {
    if (Array.isArray(content.outputs)) {
        return content.outputs.filter((o): o is string => typeof o === "string");
    }
    return graph.nodes
        .filter((n) => n.kind === "operator")
        .flatMap((n) => n.outputs.map((p) => `${n.id}.${p.name}`));
}

// 勾上、去掉一个流程输出。原来没写 outputs 的，先写成全部输出端口再改。
export function setFlowOutput(content: Json, graph: FlowGraph, key: string, on: boolean): Json {
    const current = flowOutputs(content, graph);
    if (current.includes(key) === on) return content;
    return { ...content, outputs: on ? [...current, key] : current.filter((o) => o !== key) };
}

// 工件编号取自哪个输出；null 是不从图上读（文件里删掉这一项）。
export function setPartIdFrom(content: Json, key: string | null): Json {
    if (partIdFrom(content) === key) return content;
    if (key !== null) return { ...content, part_id_from: key };
    const { part_id_from: _removed, ...rest } = content;
    return rest;
}

// 写位置：节点写进节点的 ui，流程输入（input.<名称>）写进顶层 ui.inputs.<名称>。ui 里别的键留着。
// onlyMissing 为 true 时只给还没有位置的写（开始改的时候把自动排的位置定下来，免得改一处全图跟着重排）。
export function setPositions(
    content: Json,
    positions: ReadonlyMap<string, XY>,
    onlyMissing = false,
): Json {
    const parsed = parseFlow(content);
    if (!parsed.ok) return content;
    const has = new Set<string>();
    for (const n of parsed.flow.nodes) if (n.position !== null) has.add(n.id);
    for (const i of parsed.flow.inputs) if (i.position !== null) has.add(INPUT_PREFIX + i.name);
    const wanted = (id: string) => positions.has(id) && !(onlyMissing && has.has(id));

    let next = mapNodes(content, (n) =>
        typeof n.id === "string" && wanted(n.id)
            ? { ...n, ui: withPosition(n.ui, positions.get(n.id) as XY) }
            : n,
    );
    const inputs = parsed.flow.inputs.filter((i) => wanted(INPUT_PREFIX + i.name));
    if (inputs.length > 0) {
        const ui = isRecord(next.ui) ? next.ui : {};
        const saved: Json = { ...(isRecord(ui.inputs) ? ui.inputs : {}) };
        for (const i of inputs) {
            saved[i.name] = withPosition(saved[i.name], positions.get(INPUT_PREFIX + i.name) as XY);
        }
        next = { ...next, ui: { ...ui, inputs: saved } };
    }
    return next;
}

// 工位文件已经先保存。这里仅改草稿，一次撤销能还原输入、连线和位置。
export function sameInputs(content: Json, names: readonly string[]) {
    return (
        Array.isArray(content.inputs) &&
        content.inputs.length === names.length &&
        content.inputs.every(
            (v: unknown, i: number) => isRecord(v) && v.name === names[i] && v.type === "Image",
        )
    );
}

export function alignInputs(
    content: Json,
    names: readonly string[],
    changes: readonly [string, string | null][] = [],
): Json {
    if (!names.length || sameInputs(content, names)) return content;
    const before = Array.isArray(content.inputs)
        ? content.inputs.filter(isRecord).map((v) => String(v.name))
        : [];
    const rename = new Map<string, string>();
    for (const key of before) {
        const name =
            before.length === 1
                ? names[0]!
                : changes.reduce<string | null>((n, [old, to]) => (n === old ? to : n), key);
        if (name !== null && names.includes(name)) rename.set(key, name);
    }
    // 改名后重开页面时已没有本地改名记录。只有一对输入无法对应时才按改名处理。
    const missing = before.filter((n) => !rename.has(n));
    const added = names.filter((n) => ![...rename.values()].includes(n));
    if (!changes.length && missing.length === 1 && added.length === 1)
        rename.set(missing[0]!, added[0]!);
    const source = (key: unknown) => {
        if (typeof key !== "string" || !key.startsWith(INPUT_PREFIX)) return key;
        const input = rename.get(key.slice(INPUT_PREFIX.length));
        return input === undefined ? undefined : INPUT_PREFIX + input;
    };
    const next = mapNodes(content, (node) => {
        if (!isRecord(node.inputs)) return node;
        const inputs = Object.fromEntries(
            Object.entries(node.inputs)
                .map(([k, v]) => [k, source(v)])
                .filter(([, v]) => v !== undefined),
        );
        return { ...node, inputs };
    });
    const out: Json = { ...next, inputs: names.map((name) => ({ name, type: "Image" })) };
    if (Array.isArray(content.outputs))
        out.outputs = content.outputs.map(source).filter((v) => v !== undefined);
    if (isRecord(content.ui) && isRecord(content.ui.inputs)) {
        const positions = Object.entries(content.ui.inputs)
            .filter(([k]) => rename.has(k))
            .map(([k, v]) => [rename.get(k)!, v]);
        out.ui = { ...content.ui, inputs: Object.fromEntries(positions) };
    }
    return out;
}
