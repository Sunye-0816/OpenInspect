// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 算子列表：按层分组（算子名点前面的部分，顺序同处理链），能按中文名、算子名、说明搜索。拖进画布加节点；
// 触摸屏上拖不动时点一下也行，加在画布中间。

import { type DragEvent, useMemo, useState } from "react";
import type { OperatorInfo } from "../api/types";
import { OPERATOR_DRAG_TYPE } from "./FlowCanvas";

// 层的中文名，顺序同处理链；没列的放在最后，用层名本身。
const LAYERS: [string, string][] = [
    ["acquire", "采集"],
    ["preprocess", "预处理"],
    ["calib", "标定"],
    ["locate", "定位"],
    ["detect", "检测"],
    ["segment", "分割"],
    ["anomaly", "缺陷"],
    ["read", "读码、读文字"],
    ["measure", "测量"],
    ["judge", "判定"],
    ["io", "对外输出"],
    ["python", "自己写的（Python）"],
];

export function layerOfOperator(name: string): string {
    const dot = name.indexOf(".");
    return dot > 0 ? name.slice(0, dot) : name;
}

export interface OperatorGroup {
    layer: string;
    title: string;
    operators: OperatorInfo[];
}

// 按层分组，层按处理链排，层里按中文名排。query 不区分大小写，匹配中文名、算子名或说明。
export function groupOperators(operators: readonly OperatorInfo[], query: string): OperatorGroup[] {
    const q = query.trim().toLowerCase();
    const matched = operators.filter(
        (o) =>
            q === "" ||
            o.label.toLowerCase().includes(q) ||
            o.name.toLowerCase().includes(q) ||
            o.summary.toLowerCase().includes(q),
    );
    const groups = new Map<string, OperatorInfo[]>();
    for (const o of matched) {
        const layer = layerOfOperator(o.name);
        groups.set(layer, [...(groups.get(layer) ?? []), o]);
    }
    const order = (layer: string) => {
        const i = LAYERS.findIndex(([l]) => l === layer);
        return i < 0 ? LAYERS.length : i;
    };
    return [...groups.entries()]
        .sort(([a], [b]) => order(a) - order(b) || a.localeCompare(b))
        .map(([layer, list]) => ({
            layer,
            title: LAYERS.find(([l]) => l === layer)?.[1] ?? layer,
            operators: list.sort((a, b) =>
                (a.label || a.name).localeCompare(b.label || b.name, "zh-CN"),
            ),
        }));
}

interface Props {
    operators: readonly OperatorInfo[];
    disabled: boolean;
    onAdd(op: string): void;
}

export function OperatorPalette({ operators, disabled, onAdd }: Props) {
    const [query, setQuery] = useState("");
    const groups = useMemo(() => groupOperators(operators, query), [operators, query]);

    function onDragStart(e: DragEvent, op: string) {
        e.dataTransfer.setData(OPERATOR_DRAG_TYPE, op);
        e.dataTransfer.effectAllowed = "copy";
    }

    return (
        <aside className="flow-palette" aria-label="算子" data-testid="flow-palette">
            <input
                type="search"
                placeholder="搜索算子"
                aria-label="搜索算子"
                value={query}
                onChange={(e) => setQuery(e.target.value)}
            />
            {groups.length === 0 && <p className="placeholder">没有找到。</p>}
            {groups.map((g) => (
                <section key={g.layer}>
                    <h3>{g.title}</h3>
                    <ul>
                        {g.operators.map((o) => (
                            <li key={o.name}>
                                <button
                                    type="button"
                                    draggable={!disabled}
                                    disabled={disabled}
                                    title={`${o.name}\n${o.summary}\n拖进画布，或者点一下加在画布中间`}
                                    onDragStart={(e) => onDragStart(e, o.name)}
                                    onClick={() => onAdd(o.name)}
                                    data-op={o.name}
                                >
                                    <span className="palette-label">{o.label || o.name}</span>
                                    <span className="palette-name">{o.name}</span>
                                </button>
                            </li>
                        ))}
                    </ul>
                </section>
            ))}
        </aside>
    );
}
