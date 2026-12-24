// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 教字模的对话框开着时的试跑：内容变了、停手半秒以后跑一次。服务同一时间只跑一个试跑，所以跑着的时候又变了，
// 跑完再跑最新的；试跑面板或者别人正占着时过一会儿再试。

import { useCallback, useEffect, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError } from "../api/errors";
import type { TryImageRef, TryResult } from "../api/types";
import { tryErrorOf } from "./tryRun";

const DELAY_MS = 500;
const BUSY_RETRY_MS = 500;
const BUSY_RETRIES = 20;

// 要跑的：流程，和写的内容（一行一项）。变没变看是不是同一个对象。
export interface TeachJob {
    content: unknown;
    expected: readonly string[];
}

export interface TeachRun {
    // 最近一次跑完的结果；还没跑完过时为 null。
    done: { job: TeachJob; result: TryResult } | null;
    error: string | null;
    retry(): void;
}

function wait(ms: number): Promise<void> {
    return new Promise((resolve) => setTimeout(resolve, ms));
}

async function tryWhenFree(
    station: string,
    content: unknown,
    image: TryImageRef,
    closed: () => boolean,
): Promise<TryResult> {
    for (let left = BUSY_RETRIES; ; left--) {
        try {
            return await api.tryFlow(station, { content, image });
        } catch (e) {
            const busy = e instanceof ApiError && e.reason === "busy";
            if (!busy || left === 0 || closed()) throw e;
            await wait(BUSY_RETRY_MS);
        }
    }
}

export function useTeachRun(station: string, image: TryImageRef, job: TeachJob): TeachRun {
    const [done, setDone] = useState<TeachRun["done"]>(null);
    const [error, setError] = useState<string | null>(null);
    const wanted = useRef(job);
    const busy = useRef(false);
    const closed = useRef(false);

    const run = useCallback(async () => {
        if (busy.current) return;
        busy.current = true;
        let last: TeachJob | null = null;
        while (!closed.current && last !== wanted.current) {
            const now: TeachJob = wanted.current;
            last = now;
            try {
                const result = await tryWhenFree(station, now.content, image, () => closed.current);
                if (closed.current || now !== wanted.current) continue;
                setDone({ job: now, result });
                const failed = result.error;
                setError(failed === null ? null : `跑到一半出错了：${failed.message}`);
            } catch (e) {
                if (closed.current || now !== wanted.current) continue;
                const { text, detail } = tryErrorOf(e);
                setError(detail === null ? text : `${text}（${detail}）`);
            }
        }
        busy.current = false;
    }, [station, image]);

    const first = useRef(true);
    useEffect(() => {
        closed.current = false;
        const timer = setTimeout(
            () => {
                wanted.current = job;
                void run();
            },
            first.current ? 0 : DELAY_MS,
        );
        first.current = false;
        return () => clearTimeout(timer);
    }, [job, run]);
    useEffect(
        () => () => {
            closed.current = true;
        },
        [],
    );
    return { done, error, retry: () => void run() };
}
