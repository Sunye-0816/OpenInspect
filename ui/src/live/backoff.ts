// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

// 断线重连前等多久：第一次 1 秒，之后每次加倍，最多 10 秒。连上（收到 welcome）以后从头算。
export const FIRST_RETRY_MS = 1000;
export const MAX_RETRY_MS = 10000;

export function nextRetryDelay(previousMs: number | null): number {
    if (previousMs === null || !(previousMs > 0)) return FIRST_RETRY_MS;
    return Math.min(previousMs * 2, MAX_RETRY_MS);
}
