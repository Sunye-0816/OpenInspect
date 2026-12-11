// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { expect, test } from "@playwright/test";
import { FIRST_RETRY_MS, MAX_RETRY_MS, nextRetryDelay } from "../../src/live/backoff";

test("断线重连：1 秒起每次加倍，最多 10 秒", () => {
    const delays: number[] = [];
    let delay: number | null = null;
    for (let i = 0; i < 6; i++) {
        delay = nextRetryDelay(delay);
        delays.push(delay);
    }
    expect(delays).toEqual([1000, 2000, 4000, 8000, 10000, 10000]);
    expect(nextRetryDelay(null)).toBe(FIRST_RETRY_MS);
    expect(nextRetryDelay(MAX_RETRY_MS)).toBe(MAX_RETRY_MS);
});
