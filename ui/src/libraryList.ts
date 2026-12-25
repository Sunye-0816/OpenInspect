// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 模型库、字模库、Python 算子的列表：几个页面都用，库变了、重新连上时各自重新读。

import { useCallback, useEffect, useState } from "react";
import { ApiError, describeError } from "./api/errors";

export interface LibraryList<T> {
    items: T | null; // null：还没读到
    error: string | null;
    reload(): void;
}

export interface Library<T> {
    // 库变了：用着这个列表的页面都重新读。
    changed(): void;
    useList(): LibraryList<T>;
}

// failed：读的时候出了界面自己的错时怎么说。
export function makeLibrary<T>(read: () => Promise<T>, failed: string): Library<T> {
    const listeners = new Set<() => void>();

    function useList(): LibraryList<T> {
        const [items, setItems] = useState<T | null>(null);
        const [error, setError] = useState<string | null>(null);
        const [loads, setLoads] = useState(0);
        const reload = useCallback(() => setLoads((n) => n + 1), []);
        useEffect(() => {
            listeners.add(reload);
            return () => {
                listeners.delete(reload);
            };
        }, [reload]);
        useEffect(() => {
            let cancelled = false;
            read().then(
                (value) => {
                    if (cancelled) return;
                    setItems(() => value);
                    setError(null);
                },
                (e: unknown) => {
                    if (!cancelled) setError(e instanceof ApiError ? describeError(e) : failed);
                },
            );
            return () => {
                cancelled = true;
            };
        }, [loads]);
        return { items, error, reload };
    }

    return {
        changed() {
            for (const listener of listeners) listener();
        },
        useList,
    };
}
