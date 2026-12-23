// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 把一个文件夹的文件传进数据集：几个一起传，连接断了自己再试几次。传过的记在 sent 里，出错以后接着传。

import { api } from "./api/client";
import { ApiError } from "./api/errors";

const AT_ONCE = 4;
const RETRY_MS = [1000, 3000, 9000];

export interface UploadItem {
    path: string;
    file: Blob;
}

// 等一会儿，取消了马上返回。
function pause(ms: number, signal: AbortSignal): Promise<void> {
    return new Promise((resolve) => {
        const timer = setTimeout(resolve, ms);
        signal.addEventListener("abort", () => {
            clearTimeout(timer);
            resolve();
        });
    });
}

async function putFile(dataset: string, item: UploadItem, signal: AbortSignal): Promise<void> {
    for (let attempt = 0; ; attempt++) {
        signal.throwIfAborted();
        try {
            await api.putDatasetFile(dataset, item.path, item.file);
            return;
        } catch (e) {
            const wait = RETRY_MS[attempt];
            if (!(e instanceof ApiError) || e.status !== 0 || wait === undefined) throw e;
            await pause(wait, signal);
        }
    }
}

// 都传完了才返回；取消、出错时等正在传的几个停下来再抛出，免得返回以后还有文件放进去。
export async function uploadFiles(
    dataset: string,
    items: readonly UploadItem[],
    sent: Set<string>,
    onSent: () => void,
    signal: AbortSignal,
): Promise<void> {
    const waiting = items.filter((i) => !sent.has(i.path));
    const stop = new AbortController();
    const either = AbortSignal.any([signal, stop.signal]);
    async function work(): Promise<void> {
        for (let item = waiting.shift(); item !== undefined; item = waiting.shift()) {
            await putFile(dataset, item, either);
            sent.add(item.path);
            onSent();
        }
    }
    const errors: unknown[] = [];
    await Promise.all(
        Array.from({ length: AT_ONCE }, () =>
            work().catch((e: unknown) => {
                errors.push(e);
                stop.abort();
            }),
        ),
    );
    signal.throwIfAborted();
    if (errors.length > 0) throw errors[0];
}
