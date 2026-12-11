// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 单元测试里代替浏览器的“下一帧”：flush() 时才执行排着的回调。

export function manualFrames() {
    const queued: (() => void)[] = [];
    return {
        schedule: (callback: () => void) => {
            queued.push(callback);
        },
        flush: () => {
            for (const callback of queued.splice(0)) callback();
        },
        get waiting() {
            return queued.length;
        },
    };
}
