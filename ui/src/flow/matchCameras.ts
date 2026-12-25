// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 让流程的图像输入跟上工位的相机（任务 040）：每台相机对应流程的一个输入，名字一样，次序不管（同服务的检查）。
// 工位加了、删了、改名了相机以后，流程里的输入和连线照着改；改的是草稿，保存还是另外点。

import { parseFlow, type XY } from "./flowFile";
import type { FlowGraph } from "./graph";
import { freeSpot, GAP_Y, nodeSize, placeNodes } from "./layout";

type Json = Record<string, unknown>;

export interface InputChanges {
    renamed: [from: string, to: string][]; // 连线跟着改到新名字上
    added: string[];
    removed: string[]; // 接在它上面的线一起去掉
}

function isRecord(v: unknown): v is Json {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

// 在相机窗口里改过的名字，按先后；第二项为 null 时是删掉了这台相机。
export type CameraRename = readonly [from: string, to: string | null];

// 流程的输入要怎么改才和相机一样，cameras 是工位的相机名，第一台是主相机。已经一样、没有相机时为 null。
// 这次打开页面以后改过的名字记在 log 里，照着它对。对不出来的（重开过页面，工位文件里只有改完的名字），把流程里多出来的
// 和相机多出来的按次序一对一当成改了名：只有一个输入的流程这样就接到主相机上。换了几台时可能猜错，所以界面上先写明怎么改。
export function inputChanges(
    content: unknown,
    cameras: readonly string[],
    log: readonly CameraRename[] = [],
): InputChanges | null {
    const parsed = parseFlow(content);
    if (!parsed.ok || cameras.length === 0) return null;
    const names = parsed.flow.inputs.map((i) => i.name);
    if (names.length === cameras.length && names.every((name) => cameras.includes(name)))
        return null;
    const now = new Map(
        names.map((name) => [
            name,
            log.reduce<string | null>((n, [from, to]) => (n === from ? to : n), name),
        ]),
    );
    const target = new Map<string, string>();
    const free = new Set(cameras);
    const take = (name: string, to: string | null | undefined) => {
        if (to == null || target.has(name) || !free.delete(to)) return;
        target.set(name, to);
    };
    // 先认记着的名字，再认没变的名字，剩下的按次序对；删掉的不拿别的相机顶上，除非流程只有这一个输入。
    for (const name of names) take(name, now.get(name));
    for (const name of names) take(name, name);
    for (const name of names)
        if (now.get(name) !== null || names.length === 1) take(name, [...free][0]);
    return {
        renamed: [...target].filter(([from, to]) => from !== to),
        added: [...free],
        removed: names.filter((name) => !target.has(name)),
    };
}

// 写给人看的一句话，例如“image 改成 top，接好的线跟着走；加上 side”。
export function changesText({ renamed, added, removed }: InputChanges): string {
    const parts: string[] = [];
    if (renamed.length > 0) {
        const names = renamed.map(([from, to]) => `${from} 改成 ${to}`).join("、");
        parts.push(`${names}，接好的线跟着走`);
    }
    if (added.length > 0) parts.push(`加上 ${added.join("、")}`);
    if (removed.length > 0) parts.push(`去掉 ${removed.join("、")} 和从它接出去的线`);
    return parts.join("；");
}

// 按 changes 改流程内容：输入的次序换成和相机一样，画布上的位置跟着改名。别的不动。
export function applyInputChanges(
    content: Json,
    cameras: readonly string[],
    changes: InputChanges,
): Json {
    const to = new Map(changes.renamed);
    const removed = new Set(changes.removed);
    // 连线的来源：input.<名称>，别的原样；去掉的为 null。
    const source = (key: unknown): unknown => {
        if (typeof key !== "string" || !key.startsWith("input.")) return key;
        const name = key.slice("input.".length);
        if (removed.has(name)) return null;
        return to.has(name) ? `input.${to.get(name)}` : key;
    };
    const nodes = (content.nodes as unknown[]).map((node) => {
        if (!isRecord(node) || !isRecord(node.inputs)) return node;
        const links = Object.entries(node.inputs);
        const next = links.map(([port, key]) => [port, source(key)] as const);
        if (next.every(([, key], i) => key === links[i]![1])) return node;
        return { ...node, inputs: Object.fromEntries(next.filter(([, key]) => key !== null)) };
    });
    const inputs = cameras.map((name) => ({ name, type: "Image" }));
    const result: Json = { ...content, inputs, nodes };
    if (isRecord(content.ui) && isRecord(content.ui.inputs)) {
        const positions = Object.entries(content.ui.inputs)
            .filter(([name]) => !removed.has(name))
            .map(([name, at]) => [to.get(name) ?? name, at]);
        result.ui = { ...content.ui, inputs: Object.fromEntries(positions) };
    }
    return result;
}

// 新加的输入放在哪：接着最下面那个输入往下排，被占了就近挪开。graph 是改完以后的图。
export function newInputPositions(
    graph: FlowGraph,
    added: readonly string[],
): ReadonlyMap<string, XY> {
    const placed = placeNodes(graph);
    const isNew = new Set(added.map((name) => `input.${name}`));
    const boxes = graph.nodes
        .filter((n) => !isNew.has(n.id))
        .map((n) => ({ input: n.kind === "input", at: placed.get(n.id)!, size: nodeSize(n) }));
    const positions = new Map<string, XY>();
    for (const node of graph.nodes) {
        if (!isNew.has(node.id)) continue;
        const above = boxes
            .filter((b) => b.input)
            .reduce<(typeof boxes)[number] | null>(
                (low, b) => (low === null || b.at.y > low.at.y ? b : low),
                null,
            );
        const size = nodeSize(node);
        const want =
            above === null
                ? placed.get(node.id)!
                : { x: above.at.x, y: above.at.y + above.size.height + GAP_Y };
        const at = freeSpot(want, size, boxes);
        positions.set(node.id, at);
        boxes.push({ input: true, at, size });
    }
    return positions;
}
