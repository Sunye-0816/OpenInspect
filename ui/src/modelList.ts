// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 模型库的列表：“模型”页和流程的参数面板都用。

import { api } from "./api/client";
import type { ModelInfo } from "./api/types";
import { makeLibrary } from "./libraryList";

const library = makeLibrary(async () => (await api.models()).models, "读模型库出错");

// App 收到 models_changed、config_changed 和 welcome（断开期间的推送会漏掉）时调用。
export const modelsChanged = library.changed;

export interface ModelList {
    models: ModelInfo[] | null; // null：还没读到
    error: string | null;
    reload(): void;
}

export function useModels(): ModelList {
    const { items, error, reload } = library.useList();
    return { models: items, error, reload };
}
