// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 这个页面要订阅什么（docs/api/service-api.md 4.2）。每件的结果和每秒的统计总是要；预览图只在运行画面
// 看得见时要，长边按格子里画布的实际像素算：本机最多 1024、每秒 10 张；别的电脑最多 640、每秒 4 张
// （局域网 100 Mbit/s 时 4 个工位也够用）。页面切到后台、窗口最小化时不要预览图，工控机上不白白解码。

import type { Subscription } from "./messages";

export const LOCAL_PREVIEW = { maxSide: 1024, maxFps: 10 } as const;
export const REMOTE_PREVIEW = { maxSide: 640, maxFps: 4 } as const;

// 按 64 像素往上取整：拖动窗口时不用每变一个像素就重新订阅一次。
const SIDE_STEP = 64;
const MIN_SIDE = 16; // 接口允许的最小值

// 和服务的判断一样（apps/oi_station/http_rules.cpp 的 isLoopbackAddress）：127.x.x.x、::1，
// 以及写成 ::ffff:127.x.x.x 的。
export function isLocalClient(address: string): boolean {
    if (address === "::1") return true;
    const prefix = "::ffff:";
    const v4 = address.toLowerCase().startsWith(prefix) ? address.slice(prefix.length) : address;
    return /^127\.\d{1,3}\.\d{1,3}\.\d{1,3}$/.test(v4);
}

export interface SubscriptionInput {
    local: boolean; // 本机打开的页面
    showPreview: boolean; // 运行画面在前台，页面看得见
    previewSide: number; // 格子里画布最长的边（设备像素）；还没排好版时为 0
}

export function liveSubscription(input: SubscriptionInput): Subscription {
    const subscription: Subscription = { results: true, stats: true };
    if (input.showPreview && input.previewSide > 0) {
        const limit = input.local ? LOCAL_PREVIEW : REMOTE_PREVIEW;
        const side = Math.ceil(input.previewSide / SIDE_STEP) * SIDE_STEP;
        subscription.preview = {
            max_side: Math.min(limit.maxSide, Math.max(MIN_SIDE, side)),
            max_fps: limit.maxFps,
        };
    }
    return subscription;
}
