// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 界面上的中文说法和数字的写法。

import type { Me, Role, RunStateName, StationStateName } from "./api/types";
import type { CycleMessage, TriggerMissedMessage } from "./live/messages";

export const ROLE_TEXT: Record<Role, string> = {
    viewer: "操作工",
    engineer: "工程师",
    admin: "管理员",
};

export const RUN_STATE_TEXT: Record<RunStateName, string> = {
    stopped: "已停止",
    starting: "正在开始",
    running: "运行中",
    stopping: "正在停止",
};

export const STATION_STATE_TEXT: Record<StationStateName, string> = {
    stopped: "已停止",
    waiting_camera: "等相机",
    running: "运行中",
    reconnecting: "重连中",
};

// 一件的总判定。不只靠颜色：OK、NG 这些字也写出来。
export const OUTCOME_TEXT: Record<CycleMessage["outcome"], string> = {
    pass: "OK",
    fail: "NG",
    none: "无判定",
    error: "出错",
};

// 拍照信号没拍成的原因。
export const MISSED_TEXT: Record<TriggerMissedMessage["reason"], string> = {
    not_running: "没拍：没在运行",
    not_ready: "没拍：相机没连上",
    busy: "没拍：上一件还没做完",
    no_image: "拍了，但是没收到图",
};

// 测量值、输出的数：整数照原样写（计数不能被四舍五入），小数最多 6 位有效数字；没有值时写“—”。
const DECIMAL = new Intl.NumberFormat("zh-CN", { maximumSignificantDigits: 6, useGrouping: false });

export function formatNumber(v: number | null): string {
    if (v === null || !Number.isFinite(v)) return "—";
    if (Number.isInteger(v) && Math.abs(v) <= Number.MAX_SAFE_INTEGER)
        return String(v === 0 ? 0 : v);
    return DECIMAL.format(v);
}

// 耗时、速率这类保留一位小数的数。
export function formatFixed(v: number | null, digits = 1): string {
    return v === null || !Number.isFinite(v) ? "—" : v.toFixed(digits);
}

// 顶栏上的“谁、什么角色”。本机不登录按操作工看。
export function userText(me: Me): string {
    return `${me.user ?? "本机（未登录）"} · ${ROLE_TEXT[me.role]}`;
}

// 服务给的是带时区的 RFC 3339 时间（服务那台电脑的本地时间），直接取日期和时分秒。
export function timeText(rfc3339: string): string {
    return rfc3339.slice(0, 19).replace("T", " ");
}
