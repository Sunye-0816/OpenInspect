// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 节点的大小和自动排布。节点的宽高由这里算好、交给 React Flow 固定下来，CSS 里各部分的高度和这里的
// 常量一致，所以排布用的大小就是画出来的大小。
//
// 自动排：按依赖分层，流程输入在第 0 列，算子的列号是它最长的来源链的长度，从左到右；同一列按文件里的
// 顺序从上到下，各列竖直居中。不用布局库。

import type { XY } from "./flowFile";
import type { FlowGraph, NodeView } from "./graph";

export const NODE_WIDTH = 240;
export const NODE_BORDER = 2;
export const HEAD_HEIGHT = 48;
export const BADGE_HEIGHT = 24;
export const PORT_PADDING = 6;
export const PORT_HEIGHT = 26;
// 列之间留给连线，节点之间留一点空。
export const GAP_X = 96;
export const GAP_Y = 32;

export interface Size {
    width: number;
    height: number;
}

export function nodeSize(n: NodeView): Size {
    const rows = Math.max(n.inputs.length, n.outputs.length, 1);
    const badges = n.missing || n.sideEffects ? BADGE_HEIGHT : 0;
    return {
        width: NODE_WIDTH,
        height: 2 * NODE_BORDER + HEAD_HEIGHT + badges + 2 * PORT_PADDING + rows * PORT_HEIGHT,
    };
}

// 每个节点的列号，从 0 开始。文件坏了有环时，环上的节点不再往上找，照样有列号。
export function layerOf(graph: FlowGraph): Map<string, number> {
    const sources = new Map<string, string[]>();
    for (const e of graph.edges) {
        const list = sources.get(e.target) ?? [];
        list.push(e.source);
        sources.set(e.target, list);
    }
    const kinds = new Map(graph.nodes.map((n) => [n.id, n.kind]));
    const layer = new Map<string, number>();
    const visiting = new Set<string>();
    const visit = (id: string): number => {
        const known = layer.get(id);
        if (known !== undefined) return known;
        if (kinds.get(id) === "input") {
            layer.set(id, 0);
            return 0;
        }
        if (visiting.has(id)) return 0;
        visiting.add(id);
        let l = 1;
        for (const s of sources.get(id) ?? []) l = Math.max(l, visit(s) + 1);
        visiting.delete(id);
        layer.set(id, l);
        return l;
    };
    for (const n of graph.nodes) visit(n.id);
    // 没有流程输入时第 0 列是空的：整体左移。
    const min = Math.min(...layer.values());
    if (min > 0) for (const [id, l] of layer) layer.set(id, l - min);
    return layer;
}

// 全部节点自动排的位置（左上角）。
export function autoLayout(graph: FlowGraph): Map<string, XY> {
    const layer = layerOf(graph);
    const columns: NodeView[][] = [];
    for (const n of graph.nodes) {
        const l = layer.get(n.id) ?? 0;
        while (columns.length <= l) columns.push([]);
        columns[l]?.push(n);
    }
    const columnHeight = (column: NodeView[]) =>
        column.reduce((sum, n) => sum + nodeSize(n).height, 0) +
        GAP_Y * Math.max(0, column.length - 1);
    const tallest = Math.max(0, ...columns.map(columnHeight));
    const positions = new Map<string, XY>();
    columns.forEach((column, l) => {
        let y = (tallest - columnHeight(column)) / 2;
        for (const n of column) {
            positions.set(n.id, { x: l * (NODE_WIDTH + GAP_X), y });
            y += nodeSize(n).height + GAP_Y;
        }
    });
    return positions;
}

interface Box {
    minX: number;
    minY: number;
    maxX: number;
    maxY: number;
}

function boundsOf(nodes: NodeView[], at: (n: NodeView) => XY): Box {
    const box = { minX: Infinity, minY: Infinity, maxX: -Infinity, maxY: -Infinity };
    for (const n of nodes) {
        const p = at(n);
        const size = nodeSize(n);
        box.minX = Math.min(box.minX, p.x);
        box.minY = Math.min(box.minY, p.y);
        box.maxX = Math.max(box.maxX, p.x + size.width);
        box.maxY = Math.max(box.maxY, p.y + size.height);
    }
    return box;
}

// 每个节点画在哪里：文件里写了位置的照用；没写的自动排。只有一部分写了位置时（比如在文件里手加了节点），
// 没写的按自动排好的相对位置整块放到写了位置的节点下面，不和它们重叠。
export function placeNodes(graph: FlowGraph): Map<string, XY> {
    const fixed = graph.nodes.filter((n) => n.position !== null);
    const free = graph.nodes.filter((n) => n.position === null);
    const auto = autoLayout(graph);
    const autoAt = (n: NodeView) => auto.get(n.id) ?? { x: 0, y: 0 };
    if (fixed.length === 0) return auto;
    const placed = new Map<string, XY>();
    for (const n of fixed) if (n.position !== null) placed.set(n.id, n.position);
    if (free.length === 0) return placed;
    const fixedBox = boundsOf(fixed, (n) => n.position ?? autoAt(n));
    const freeBox = boundsOf(free, autoAt);
    const dx = fixedBox.minX - freeBox.minX;
    const dy = fixedBox.maxY + 2 * GAP_Y - freeBox.minY;
    for (const n of free) {
        const p = autoAt(n);
        placed.set(n.id, { x: p.x + dx, y: p.y + dy });
    }
    return placed;
}

// 点算子列表加的节点和别的节点叠在一起时，就近找一块空地（四周留 GAP_Y）：以想放的位置为中心，按半个节点
// 的步长往外找，先找离得近的，一样近的先下后上、先右后左。附近都占满了就放在原处。
export function freeSpot(want: XY, size: Size, others: readonly { at: XY; size: Size }[]): XY {
    const clear = (p: XY) =>
        others.every(
            (o) =>
                p.x + size.width + GAP_Y <= o.at.x ||
                o.at.x + o.size.width + GAP_Y <= p.x ||
                p.y + size.height + GAP_Y <= o.at.y ||
                o.at.y + o.size.height + GAP_Y <= p.y,
        );
    const stepX = (size.width + GAP_Y) / 2;
    const stepY = (size.height + GAP_Y) / 2;
    const candidates: XY[] = [];
    for (let i = -12; i <= 12; i++) {
        for (let j = -12; j <= 12; j++) {
            candidates.push({ x: want.x + i * stepX, y: want.y + j * stepY });
        }
    }
    const distance = (p: XY) => Math.hypot(p.x - want.x, p.y - want.y);
    candidates.sort((a, b) => distance(a) - distance(b) || b.y - a.y || b.x - a.x);
    return candidates.find(clear) ?? want;
}
