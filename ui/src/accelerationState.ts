// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 显卡加速的状态和最近一次显卡检查。有页面在看时用 HTTP 读一次，以后靠 acceleration、acceleration_check 推送
// 更新；重新连上服务时再读。

import { useSyncExternalStore } from "react";
import { api } from "./api/client";
import type { Acceleration, GpuCheck } from "./api/types";

export interface AccelerationState {
    acceleration: Acceleration | null; // null：还没读到
    check: GpuCheck | null; // null：没检查过，或者还没读到
}

let current: AccelerationState = { acceleration: null, check: null };
// 每次更新加一，免得晚到的 HTTP 回复盖掉推送。
const versions = { acceleration: 0, check: 0 };
const listeners = new Set<() => void>();

function set(change: Partial<AccelerationState>): void {
    if (change.acceleration !== undefined) versions.acceleration++;
    if (change.check !== undefined) versions.check++;
    current = { ...current, ...change };
    for (const listener of listeners) listener();
}

export function updateAcceleration(acceleration: Acceleration): void {
    set({ acceleration });
}

export function updateGpuCheck(check: GpuCheck): void {
    // 很快就做完了，开始检查的回复比推送晚到。
    const old = current.check;
    if (old?.id === check.id && old.started_at === check.started_at && old.state !== "running") {
        return;
    }
    set({ check });
}

export function refreshAcceleration(): void {
    const asked = { ...versions };
    api.acceleration().then(
        (acceleration) => {
            if (asked.acceleration === versions.acceleration) set({ acceleration });
        },
        () => undefined, // 连不上时由重新连上再读
    );
    api.gpuCheck().then(
        ({ check }) => {
            if (asked.check === versions.check) set({ check });
        },
        () => undefined,
    );
}

// App 收到 welcome 时调用。没人看的时候不读。
export function accelerationReconnected(): void {
    if (listeners.size > 0) refreshAcceleration();
}

function subscribe(listener: () => void): () => void {
    if (listeners.size === 0) refreshAcceleration();
    listeners.add(listener);
    return () => listeners.delete(listener);
}

export function useAcceleration(): AccelerationState {
    return useSyncExternalStore(subscribe, () => current);
}
