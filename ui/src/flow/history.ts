// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 撤销、重做：存每一步改完的整份内容（流程文件不大，内容之间共用没改的部分）。

export interface History<T> {
    past: readonly T[];
    present: T;
    future: readonly T[];
}

// 最多能撤销这么多步，再早的丢掉。
export const HISTORY_LIMIT = 200;

export function startHistory<T>(present: T): History<T> {
    return { past: [], present, future: [] };
}

// 改了一步：能重做的清掉。内容没变（同一个对象）时不算一步。
export function record<T>(h: History<T>, next: T): History<T> {
    if (Object.is(next, h.present)) return h;
    const past = [...h.past, h.present];
    return { past: past.slice(-HISTORY_LIMIT), present: next, future: [] };
}

export function undo<T>(h: History<T>): History<T> {
    const previous = h.past[h.past.length - 1];
    if (h.past.length === 0) return h;
    return { past: h.past.slice(0, -1), present: previous as T, future: [h.present, ...h.future] };
}

export function redo<T>(h: History<T>): History<T> {
    if (h.future.length === 0) return h;
    const [next, ...future] = h.future;
    return { past: [...h.past, h.present], present: next as T, future };
}
