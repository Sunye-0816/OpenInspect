// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 界面上的中文说法。

import type { Me, Role, RunStateName, StationStateName } from "./api/types";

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

// 顶栏上的“谁、什么角色”。本机不登录按操作工看。
export function userText(me: Me): string {
    return `${me.user ?? "本机（未登录）"} · ${ROLE_TEXT[me.role]}`;
}

// 服务给的是带时区的 RFC 3339 时间（服务那台电脑的本地时间），直接取日期和时分秒。
export function timeText(rfc3339: string): string {
    return rfc3339.slice(0, 19).replace("T", " ");
}
