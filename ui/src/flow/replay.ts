// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { useSyncExternalStore } from "react";
import type { Replay, ReplayRow } from "../api/types";

export const differences = (rows: ReplayRow[]) =>
    rows.filter((r) => r.before !== r.after || r.after === "error");
const same = (a: Replay, b: Replay) =>
    a.id === b.id && a.station === b.station && a.started_at === b.started_at;

// 先到的可能是终态推送，其次才是 POST 返回的起点。服务重启后编号可以复用。
export function advance(prev: Replay | undefined, next: Replay): Replay {
    if (!prev || !same(prev, next)) return next;
    if (
        prev.done > next.done ||
        prev.skipped > next.skipped ||
        (prev.state !== "running" && (next.state === "running" || prev.results))
    )
        return prev;
    return next;
}

// 即使流程页还没打开也收进度。只在发起的标签页、当前登录期间留一份当时的流程。
let latest: (Replay & { sent?: string }) | undefined;
const listeners = new Set<() => void>();
function subscribe(f: () => void) {
    listeners.add(f);
    return () => {
        listeners.delete(f);
    };
}
export const useReplay = () => useSyncExternalStore(subscribe, () => latest);
export function publishReplay(next?: Replay, sent?: string, previous?: Replay) {
    // 等 POST 时另一端可能已开了下一批。
    if (sent && next && latest && previous !== latest && !same(latest, next)) return;
    if (next && latest && same(latest, next)) {
        const current = advance(latest, next);
        if (current === latest && !sent) return;
        latest = { ...current, sent: sent ?? latest.sent };
    } else latest = next && { ...next, sent };
    listeners.forEach((f) => f());
}
