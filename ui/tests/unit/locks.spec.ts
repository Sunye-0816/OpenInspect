// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { expect, test } from "@playwright/test";
import type { LockInfo } from "../../src/api/types";
import { sameLock } from "../../src/flow/locks";

function makeLock(id: string, overrides: Partial<LockInfo> = {}): LockInfo {
    return {
        id,
        target: "flow",
        path: "D:/line1/flows/top.json",
        stations: ["top"],
        user: "zhang",
        client: "127.0.0.1",
        acquired_at: "2026-12-11T09:30:00.000+08:00",
        expires_at: "2026-12-11T09:32:00.000+08:00",
        ...overrides,
    };
}

test("sameLock 按编号 id 比较，不再依赖 acquired_at 或 user", () => {
    const a = makeLock("aaa");
    const renewed = makeLock("aaa", { expires_at: "2026-12-11T09:32:30.000+08:00" });
    const reacquired = makeLock("bbb");
    expect(sameLock(a, renewed)).toBe(true);
    expect(sameLock(a, reacquired)).toBe(false);
    expect(sameLock(a, null)).toBe(false);
    expect(sameLock(null, a)).toBe(false);
});
