// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 服务上现在的锁（接口文档 3.7）：连上时 welcome 给全部，之后按 lock 消息改。续期不推送。

import type { LockInfo } from "../api/types";
import type { ServerMessage } from "../live/messages";
import { timeText } from "../text";

export function applyLockMessage(
    locks: readonly LockInfo[],
    m: ServerMessage,
): readonly LockInfo[] {
    if (m.type === "welcome") return m.locks;
    if (m.type !== "lock") return locks;
    const rest = locks.filter((l) => !(l.target === m.target && l.path === m.path));
    return m.lock === null ? rest : [...rest, m.lock];
}

// 这个流程文件上的锁（几个工位共用一个流程文件时锁的是文件）。
export function flowLockOf(locks: readonly LockInfo[], path: string): LockInfo | null {
    return locks.find((l) => l.target === "flow" && l.path === path) ?? null;
}

// 同一次锁定：续期不变，过期以后重新锁上就是另一次。
export function sameLock(a: LockInfo | null, b: LockInfo | null): boolean {
    return a !== null && b !== null && a.acquired_at === b.acquired_at && a.user === b.user;
}

// “zhang 正在改这个流程（从 2026-12-10 13:00:00 开始，192.168.1.50）”
export function lockHolderText(lock: LockInfo): string {
    return `${lock.user} 正在改这个流程（从 ${timeText(lock.acquired_at)} 开始，${lock.client}）`;
}
