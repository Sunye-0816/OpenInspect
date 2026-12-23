// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 模型库的列表：“模型”页和流程的参数面板都用。模型库变了、重新连上时重新读。

import { useCallback, useEffect, useState } from "react";
import { api } from "./api/client";
import { ApiError, describeError } from "./api/errors";
import type { ModelInfo } from "./api/types";

const listeners = new Set<() => void>();

// App 收到 models_changed、config_changed 和 welcome（断开期间的推送会漏掉）时调用。
export function modelsChanged(): void {
    for (const listener of listeners) listener();
}

export interface ModelList {
    models: ModelInfo[] | null; // null：还没读到
    error: string | null;
    reload(): void;
}

export function useModels(): ModelList {
    const [models, setModels] = useState<ModelInfo[] | null>(null);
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
        api.models().then(
            (r) => {
                if (cancelled) return;
                setModels(r.models);
                setError(null);
            },
            (e: unknown) => {
                if (!cancelled) setError(e instanceof ApiError ? describeError(e) : "读模型库出错");
            },
        );
        return () => {
            cancelled = true;
        };
    }, [loads]);
    return { models, error, reload };
}
