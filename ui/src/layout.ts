// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面的格子怎么排：列数取工位数的平方根向上取整，行数够放下为止（1、2、2×2、3×2、3×3、4×3……）。
// 格子一样大，整屏放下，不滚动。

export interface GridSize {
    cols: number;
    rows: number;
}

export function gridSize(stations: number): GridSize {
    if (stations <= 1) return { cols: 1, rows: 1 };
    const cols = Math.ceil(Math.sqrt(stations));
    return { cols, rows: Math.ceil(stations / cols) };
}

// 图旁边最多列几项输出：格子越矮列得越少，其余的只写“还有几项”。
export function outputLimit(grid: GridSize): number {
    if (grid.rows <= 1) return 6;
    if (grid.rows === 2) return 3;
    return 2;
}
