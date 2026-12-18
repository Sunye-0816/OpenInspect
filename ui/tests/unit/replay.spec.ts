// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { expect, test } from "@playwright/test";
import { advance, differences } from "../../src/flow/replay";
import type { Replay } from "../../src/api/types";

const run: Replay = {
    station: "top",
    id: 1,
    state: "running",
    started_at: "t",
    finished_at: null,
    error: null,
    total: 8,
    done: 3,
    skipped: 2,
    changed: 0,
    errors: 0,
};
test("迟到的响应不能倒退进度、恢复已跳过的总数或覆盖终态和结果", () => {
    expect(advance(run, { ...run, done: 2 })).toBe(run);
    expect(advance(run, { ...run, total: 9, skipped: 1 })).toBe(run);
    const end: Replay = { ...run, state: "cancelled", results: [] };
    expect(advance(end, run)).toBe(end);
    expect(advance(end, { ...end, results: undefined })).toBe(end);
    expect(advance(end, { ...run, id: 2 }).id).toBe(2);
    expect(advance(end, { ...run, started_at: "u" }).state).toBe("running");
});

test("保留原顺序，判定变化和本次出错的件各列一次", () => {
    expect(
        differences([
            { record: 5, before: "pass", after: "pass", error: null },
            { record: 4, before: "fail", after: "pass", error: null },
            { record: 3, before: "error", after: "error", error: { code: "IO", message: "x" } },
            { record: 2, before: "none", after: "error", error: { code: "IO", message: "x" } },
        ]).map((row) => row.record),
    ).toEqual([4, 3, 2]);
});
