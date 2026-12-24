// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 存工位文件：存的时候才锁，存完就解开。revision 是改之前读到的版本，别人改过就存不上。

import { api } from "./api/client";
import { ApiError, describeError } from "./api/errors";
import type { LockInfo } from "./api/types";

export async function saveStationFile(content: unknown, revision: string): Promise<void> {
    const { lock } = await api.lockStationFile();
    try {
        await api.saveStationFile(content, revision);
    } finally {
        api.unlockStationFile(lock.id).catch(() => undefined);
    }
}

export function saveError(e: unknown): string {
    if (!(e instanceof ApiError)) return `没存上：${String(e)}`;
    if (e.reason === "locked") {
        const lock = (e.body as { lock?: LockInfo } | null)?.lock;
        return `没存上：${lock?.user ?? "别人"}正在改工位文件，等改完再存。`;
    }
    const detail = e.status === 400 ? `（${e.message}）` : "";
    return `没存上：${describeError(e)}${detail}`;
}
