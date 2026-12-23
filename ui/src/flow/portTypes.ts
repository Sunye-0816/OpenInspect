// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 端口类型（oi/operator.h 里 PortDef::type 的写法）的颜色和中文名。颜色不是唯一的区分：
// 悬停时写出类型，列表类型（std::vector<…>）的端口画成方的。

interface TypeStyle {
    color: string;
    label: string;
}

const BASE_TYPES: Record<string, TypeStyle> = {
    Image: { color: "#2563eb", label: "图像" },
    Region: { color: "#0d9488", label: "区域" },
    Pose2D: { color: "#7c3aed", label: "位姿" },
    Detection: { color: "#ea580c", label: "检测结果" },
    Measurement: { color: "#16a34a", label: "测量值" },
    AnomalyResult: { color: "#db2777", label: "缺陷结果" },
    Line2D: { color: "#0891b2", label: "直线" },
    Circle2D: { color: "#a16207", label: "圆" },
    bool: { color: "#64748b", label: "开关" },
    "std::int64_t": { color: "#475569", label: "整数" },
    double: { color: "#475569", label: "数" },
    "std::string": { color: "#94a3b8", label: "文字" },
};

const UNKNOWN_COLOR = "#9ca3af";

// std::vector<X> → X 和 list = true。
export function splitType(type: string): { base: string; list: boolean } {
    const m = /^std::vector<(.+)>$/.exec(type);
    return m === null ? { base: type, list: false } : { base: m[1] ?? type, list: true };
}

// 不知道类型（算子没加载）或者不认识的类型用灰色。
export function portColor(type: string | null): string {
    if (type === null) return UNKNOWN_COLOR;
    return BASE_TYPES[splitType(type).base]?.color ?? UNKNOWN_COLOR;
}

export function isListType(type: string | null): boolean {
    return type !== null && splitType(type).list;
}

// 类型的中文名，例如“图像”“位姿（多个）”；不认识的照原样。
export function typeLabel(type: string): string {
    const { base, list } = splitType(type);
    const label = BASE_TYPES[base]?.label;
    if (label === undefined) return type;
    return list ? `${label}（多个）` : label;
}
