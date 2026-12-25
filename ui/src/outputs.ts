// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面上列在图旁边的流程输出（docs/api/service-api.md 第 6 节）：测量值、异常分数和简单类型。
// 几何类型（Pose2D、Detection、Region、Line2D、Circle2D）画在图上（结果叠加），图像只有尺寸，都不列。
// 输出是服务发来的 JSON，形状不对的跳过，不报错。

import type { OutputValue } from "./live/messages";
import { formatNumber } from "./text";

export type MeasurementVerdict = "pass" | "fail" | "unknown";

export type OutputItem =
    | {
          kind: "measurement";
          key: string; // 输出的键 <节点ID>.<端口名>
          name: string;
          camera?: string; // 几台相机的工位：在哪台相机的图上量的；几台都有份时没有
          value: number | null; // NaN、无穷大写成 null
          unit: string;
          lower: number | null; // 没有下限（负无穷）时为 null
          upper: number | null;
          verdict: MeasurementVerdict;
      }
    | { kind: "anomaly"; key: string; score: number | null }
    | { kind: "text"; key: string; text: string }
    | { kind: "value"; key: string; text: string };

export interface OutputSummary {
    items: OutputItem[];
    more: number; // 没列出来的项数
}

function isRecord(v: unknown): v is Record<string, unknown> {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

function finite(v: unknown): number | null {
    return typeof v === "number" && Number.isFinite(v) ? v : null;
}

function measurement(key: string, v: unknown, camera: unknown): OutputItem | null {
    if (!isRecord(v)) return null;
    const verdict: MeasurementVerdict =
        v.verdict === "pass" || v.verdict === "fail" ? v.verdict : "unknown";
    return {
        kind: "measurement",
        key,
        name: typeof v.name === "string" && v.name !== "" ? v.name : key,
        ...(typeof camera === "string" ? { camera } : {}),
        value: finite(v.value),
        unit: typeof v.unit === "string" ? v.unit : "",
        lower: finite(v.lower),
        upper: finite(v.upper),
        verdict,
    };
}

// 按输出的顺序列出能显示的项；一个 std::vector<Measurement> 里有几个测量就是几项。
export function outputItems(outputs: Readonly<Record<string, OutputValue>>): OutputItem[] {
    const items: OutputItem[] = [];
    for (const [key, out] of Object.entries(outputs)) {
        if (!isRecord(out)) continue;
        const value = out.value;
        switch (out.type) {
            case "std::vector<Measurement>":
                if (!Array.isArray(value)) break;
                for (const m of value) {
                    const item = measurement(key, m, out.input);
                    if (item !== null) items.push(item);
                }
                break;
            case "AnomalyResult":
                if (isRecord(value))
                    items.push({ kind: "anomaly", key, score: finite(value.score) });
                break;
            case "bool":
                if (typeof value === "boolean") {
                    items.push({ kind: "value", key, text: value ? "是" : "否" });
                }
                break;
            case "std::int64_t":
            case "double":
                if (typeof value === "number" || value === null) {
                    items.push({ kind: "value", key, text: formatNumber(finite(value)) });
                }
                break;
            case "std::string":
                if (typeof value === "string") items.push({ kind: "text", key, text: value });
                break;
        }
    }
    return items;
}

// 最多列 maxItems 项。放不下时超限的测量排到前面，NG 的原因不会被截掉。
export function summarizeOutputs(
    outputs: Readonly<Record<string, OutputValue>>,
    maxItems: number,
): OutputSummary {
    let items = outputItems(outputs);
    const limit = Math.max(0, maxItems);
    if (items.length > limit) {
        const failed = (i: OutputItem) => i.kind === "measurement" && i.verdict === "fail";
        items = [...items.filter(failed), ...items.filter((i) => !failed(i))];
    }
    return { items: items.slice(0, limit), more: Math.max(0, items.length - limit) };
}

// 读到的文字写成一行（读码、OCR 一次读到几个时每个一行）：几行之间用“；”隔开，没读到时写“—”。
export function oneLineText(text: string): string {
    const lines = text.split(/\r?\n/).filter((line) => line.trim() !== "");
    return lines.length === 0 ? "—" : lines.join("；");
}

// 测量的上下限：都有时写“下限 ~ 上限”，只有一边时写“≥ 下限”或“≤ 上限”。
export function limitText(lower: number | null, upper: number | null): string {
    if (lower !== null && upper !== null) return `${formatNumber(lower)} ~ ${formatNumber(upper)}`;
    if (lower !== null) return `≥ ${formatNumber(lower)}`;
    if (upper !== null) return `≤ ${formatNumber(upper)}`;
    return "";
}
