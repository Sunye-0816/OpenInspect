// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Web Worker：连 WebSocket（docs/api/service-api.md 第 4 节）、断线自动重连、把二进制预览图解码成
// ImageBitmap 交给页面。解码和换 RGBA 都在这里做，预览图多的时候页面的主线程也不卡。

import { nextRetryDelay } from "./backoff";
import type { FromWorker, ServerMessage, Subscription, ToWorker } from "./messages";
import { decodeImage, toRgba } from "./oiim";

const UNAUTHORIZED = 4401;

let url = "";
let token: string | null = null;
let subscription: Subscription = {};
let socket: WebSocket | null = null;
let wanted = false; // 页面要连着
let retryDelay: number | null = null;
let retryTimer: ReturnType<typeof setTimeout> | null = null;

function post(message: FromWorker, transfer: Transferable[] = []): void {
    self.postMessage(message, { transfer });
}

function clearRetry(): void {
    if (retryTimer !== null) clearTimeout(retryTimer);
    retryTimer = null;
}

function closeSocket(): void {
    const old = socket;
    socket = null; // 先清掉，旧连接的事件就都不管了
    if (old !== null) old.close(1000);
}

function open(): void {
    clearRetry();
    post({ kind: "connecting" });
    const ws = new WebSocket(url);
    ws.binaryType = "arraybuffer";
    socket = ws;
    ws.onopen = () => {
        ws.send(JSON.stringify({ type: "hello", token, subscribe: subscription }));
    };
    ws.onmessage = (event: MessageEvent<string | ArrayBuffer>) => {
        if (ws !== socket) return;
        if (typeof event.data === "string") onText(event.data);
        else void onImage(event.data);
    };
    ws.onclose = (event: CloseEvent) => {
        if (ws !== socket) return;
        socket = null;
        onClosed(event.code);
    };
}

function onText(text: string): void {
    let message: unknown;
    try {
        message = JSON.parse(text);
    } catch {
        post({ kind: "bad_data", detail: "a WebSocket message is not valid JSON" });
        return;
    }
    if (typeof message !== "object" || message === null || !("type" in message)) return;
    if (message.type === "welcome") {
        retryDelay = null;
        post({ kind: "open" });
    }
    // 不认识的消息类型也转给页面，页面忽略（接口文档的兼容规则）。
    post({ kind: "message", message: message as ServerMessage });
}

async function onImage(buffer: ArrayBuffer): Promise<void> {
    try {
        const image = decodeImage(buffer);
        const { width, height } = image.header;
        const bitmap = await createImageBitmap(new ImageData(toRgba(image), width, height));
        post({ kind: "preview", header: image.header, bitmap }, [bitmap]);
    } catch (e) {
        post({ kind: "bad_data", detail: e instanceof Error ? e.message : String(e) });
    }
}

function onClosed(code: number): void {
    if (!wanted) return;
    if (code === UNAUTHORIZED) {
        wanted = false;
        post({ kind: "closed", code, retryInMs: null });
        return;
    }
    const delay = nextRetryDelay(retryDelay);
    retryDelay = delay;
    post({ kind: "closed", code, retryInMs: delay });
    retryTimer = setTimeout(() => {
        retryTimer = null;
        if (wanted) open();
    }, delay);
}

self.onmessage = (event: MessageEvent<ToWorker>) => {
    const message = event.data;
    switch (message.kind) {
        case "connect":
            url = message.url;
            token = message.token;
            subscription = message.subscribe;
            wanted = true;
            retryDelay = null;
            closeSocket();
            open();
            break;
        case "subscribe":
            subscription = message.subscribe;
            if (socket !== null && socket.readyState === WebSocket.OPEN) {
                socket.send(JSON.stringify({ type: "subscribe", ...subscription }));
            }
            break;
        case "disconnect":
            wanted = false;
            clearRetry();
            closeSocket();
            break;
    }
};
