// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读网页加密的状态（接口文档 3.29），给运行画面最上面一行和“对接”页用。

import { useCallback, useEffect, useRef, useState } from "react";
import { api } from "./api/client";
import type { HttpsState } from "./api/types";

// reloadKey 变了（重新连上服务、有人改了设置）马上再读，平时每隔 pollMs 读一次。改了设置后用 show 换成服务回的新状态。
export function useHttps(
    reloadKey: number,
    pollMs: number,
): { state: HttpsState | null; show(state: HttpsState): void } {
    const [state, setState] = useState<HttpsState | null>(null);
    const version = useRef(0); // 改设置之前就发出去的读，回来的是旧的，不要
    const show = useCallback((next: HttpsState) => {
        version.current++;
        setState(next);
    }, []);
    useEffect(() => {
        let active = true;
        let timer: ReturnType<typeof setTimeout> | undefined;
        async function poll() {
            if (document.visibilityState !== "hidden") {
                const started = version.current;
                try {
                    const next = await api.https();
                    if (active && started === version.current) setState(next);
                } catch {
                    // 连不上服务时整页有提示，这里留着上一次的，过一会儿再读。
                }
            }
            if (active) timer = setTimeout(() => void poll(), pollMs);
        }
        void poll();
        return () => {
            active = false;
            clearTimeout(timer);
        };
    }, [reloadKey, pollMs]);
    return { state, show };
}
