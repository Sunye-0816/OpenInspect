// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

// 按浏览器本地日历切天，两个端点各取自己的时区偏移，兼容夏令时。
function localTime(d: Date) {
    const mins = -d.getTimezoneOffset(),
        abs = Math.abs(mins);
    const local = new Date(+d + mins * 60000).toISOString().slice(0, 19);
    const pad = (n: number) => String(n).padStart(2, "0");
    return local + (mins < 0 ? "-" : "+") + pad(Math.floor(abs / 60)) + ":" + pad(abs % 60);
}

export function recordQuery(
    when: string,
    stations: string[],
    outcomes: string[],
    from: string,
    to: string,
    part = "",
    now = new Date(),
) {
    const p = new URLSearchParams();
    if (part !== "") p.set("part_id", part);
    for (const id of stations) p.append("station", id);
    for (const o of outcomes) p.append("outcome", o);
    if (when === "自定义") {
        if (from) p.set("from", localTime(new Date(from)));
        if (to) p.set("to", localTime(new Date(to)));
    } else if (when !== "全部") {
        const day = (offset: number) =>
            localTime(new Date(now.getFullYear(), now.getMonth(), now.getDate() + offset));
        p.set("from", day(when === "今天" ? 0 : when === "昨天" ? -1 : -6));
        p.set("to", day(when === "昨天" ? 0 : 1));
    }
    return p;
}

export function appendUnique<T extends { id: number }>(prev: T[], more: T[]) {
    const seen = new Set(prev.map((r) => r.id));
    const rows = prev.slice();
    for (const row of more)
        if (!seen.has(row.id)) {
            rows.push(row);
            seen.add(row.id);
        }
    return rows;
}
