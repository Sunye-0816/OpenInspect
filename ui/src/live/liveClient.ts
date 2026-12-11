// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 页面这边的实时连接：开一个 Worker（liveWorker.ts），把它发来的消息分给回调。

import type { FromWorker, ServerMessage, Subscription, ToWorker } from "./messages";
import type { ImageHeader } from "./oiim";

export type ConnectionStatus =
    | { state: "connecting" }
    | { state: "open" }
    | { state: "retrying"; code: number; retryInMs: number }
    | { state: "rejected" }; // 关闭码 4401：令牌不对，等重新登录以后再连

export interface LiveHandlers {
    onStatus(status: ConnectionStatus): void;
    onMessage(message: ServerMessage): void;
    // 不给时收到的预览图直接释放。
    onPreview?(header: ImageHeader, bitmap: ImageBitmap): void;
}

// 同一主机、同一端口的 /api/v1/events。
export function eventsUrl(): string {
    const scheme = location.protocol === "https:" ? "wss:" : "ws:";
    return `${scheme}//${location.host}/api/v1/events`;
}

export class LiveClient {
    private readonly worker: Worker;

    constructor(handlers: LiveHandlers) {
        this.worker = new Worker(new URL("./liveWorker.ts", import.meta.url), { type: "module" });
        this.worker.onmessage = (event: MessageEvent<FromWorker>) => {
            const m = event.data;
            switch (m.kind) {
                case "connecting":
                    handlers.onStatus({ state: "connecting" });
                    break;
                case "open":
                    handlers.onStatus({ state: "open" });
                    break;
                case "closed":
                    handlers.onStatus(
                        m.retryInMs === null
                            ? { state: "rejected" }
                            : { state: "retrying", code: m.code, retryInMs: m.retryInMs },
                    );
                    break;
                case "message":
                    handlers.onMessage(m.message);
                    break;
                case "preview":
                    if (handlers.onPreview) handlers.onPreview(m.header, m.bitmap);
                    else m.bitmap.close();
                    break;
                case "bad_data":
                    console.warn(`OpenInspect: bad data from the service: ${m.detail}`);
                    break;
            }
        };
    }

    connect(token: string | null, subscribe: Subscription): void {
        this.post({ kind: "connect", url: eventsUrl(), token, subscribe });
    }

    subscribe(subscribe: Subscription): void {
        this.post({ kind: "subscribe", subscribe });
    }

    close(): void {
        this.post({ kind: "disconnect" });
        this.worker.terminate();
    }

    private post(message: ToWorker): void {
        this.worker.postMessage(message);
    }
}
