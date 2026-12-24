// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注助手开没开、能用哪些模型（docs/api/service-api.md 3.24）。它是大家共用的，别人可能换了模型、关掉，
// 训练开始时服务也会关掉它，所以隔一会儿看一次。

import { useCallback, useEffect, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError } from "../api/errors";
import type { AssistantStatus, WeightsInfo } from "../api/types";
import { errorText } from "./useImageLabels";

// 上次用的模型记在浏览器里。
const MODEL_KEY = "openinspect.assistant.model";
const STARTING_MS = 700;
const READY_MS = 20_000;

// 助手自己说的原因，和训练任务的说法不一样的写在这里。
const REASON_TEXT: Record<string, string> = {
    out_of_memory: "显存或内存不够，换一个小一点的模型，或者关掉别的程序再试",
    environment_broken: "训练环境用不了，要重新安装",
    crashed: "标注助手中途退出了，再打开一次；一直这样就把它的权重删掉重新下载",
};

export function assistantErrorText(e: unknown): string {
    return (e instanceof ApiError ? REASON_TEXT[e.reason] : undefined) ?? errorText(e);
}

function failureText({ reason, message }: NonNullable<AssistantStatus["error"]>): string {
    return REASON_TEXT[reason ?? ""] ?? `标注助手出错了：${message}`;
}

function rememberedModel(): string | null {
    try {
        return localStorage.getItem(MODEL_KEY);
    } catch {
        return null;
    }
}

function rememberModel(model: string): void {
    try {
        localStorage.setItem(MODEL_KEY, model);
    } catch {
        // 存不了就每次从第一个开始。
    }
}

// find 是找相同的，只有 SAM 3 会；outline 是点选，都会。
export type AssistantTask = "outline" | "find";

const canDo = (task: AssistantTask, model: string | null) => task === "outline" || model === "sam3";

export interface Assistant {
    // 开着的模型做不了现在要做的事时，当成没开。
    state: AssistantStatus["state"];
    device: string | null;
    models: WeightsInfo[] | null; // 下好了权重、现在用得上的；还没读到时为 null
    model: string | null; // 开着的，或者要开的
    error: string | null;
    // 开助手，不写 model 时开上次用的。已经开着的不重开。
    start(model?: string): void;
    stop(): void;
    // 请求没做成时怎么说。助手没人用时会自己退出：这样的再打开，返回 null，打开以后接着算。
    explain(e: unknown): Promise<string | null>;
}

// task：在用助手的哪个工具，没用时为 null，不打扰服务。换到助手的工具时自动打开。
export function useAssistant(task: AssistantTask | null): Assistant {
    const [status, setStatus] = useState<AssistantStatus | null>(null);
    const [weights, setWeights] = useState<WeightsInfo[] | null>(null);
    const [picked, setPicked] = useState<string | null>(rememberedModel);
    const [refused, setRefused] = useState<string | null>(null); // 没开成的原因
    const [polls, setPolls] = useState(0); // 加一就再等一会儿看一次
    const [tries, setTries] = useState(0); // 一开始就没连上时，加一从头来
    const asked = useRef(0); // 只认最后一次的回复

    const settle = useCallback(async (call: () => Promise<{ assistant: AssistantStatus }>) => {
        const id = ++asked.current;
        try {
            const { assistant } = await call();
            if (id === asked.current) {
                setStatus(assistant);
                if (assistant.state !== "off") setRefused(null);
            }
            return assistant;
        } catch (e) {
            if (id === asked.current) setRefused(assistantErrorText(e));
            return null;
        }
    }, []);
    const refresh = useCallback(() => settle(api.assistant), [settle]);
    const launch = useCallback(
        (model: string) => {
            setRefused(null);
            void settle(() => api.startAssistant(model));
        },
        [settle],
    );

    // 上次用的还在就用它，不然用第一个。
    const usable = (list: WeightsInfo[]) => list.filter((w) => canDo(task ?? "outline", w.id));
    const preferred = (list: WeightsInfo[]) =>
        (usable(list).find((m) => m.id === picked) ?? usable(list)[0])?.id ?? null;

    // 看看开着没有、有哪些模型，没开就打开。上次出错退出的不自动再开，让用户看到原因。
    useEffect(() => {
        if (task === null) return;
        let cancelled = false;
        setRefused(null);
        Promise.all([refresh(), api.weights()]).then(
            ([now, all]) => {
                if (cancelled) return;
                const list = all.weights.filter((w) => w.use === "annotate" && w.state === "ready");
                setWeights(list);
                const model = preferred(list);
                if (now === null || model === null) return;
                const wrong = now.state !== "off" && !canDo(task, now.model);
                if (wrong || (now.state === "off" && now.error === null)) launch(model);
            },
            (e: unknown) => {
                if (!cancelled) setRefused(assistantErrorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [task, refresh, launch, tries]);

    useEffect(() => {
        if (task === null || status === null || status.state === "off") return;
        const wait = status.state === "starting" ? STARTING_MS : READY_MS;
        // 连不上时状态没变，也要接着看。
        const timer = setTimeout(() => void refresh().then(() => setPolls((n) => n + 1)), wait);
        return () => clearTimeout(timer);
    }, [task, status, polls, refresh]);

    const open =
        status !== null && status.state !== "off" && canDo(task ?? "outline", status.model)
            ? status
            : null;
    const model = open?.model ?? preferred(weights ?? []);

    return {
        state: open?.state ?? "off",
        device: open?.device ?? null,
        models: weights === null ? null : usable(weights),
        model,
        error: refused ?? (status?.error ? failureText(status.error) : null),
        start(wanted) {
            const next = wanted ?? model;
            if (status === null || weights === null) {
                if (refused !== null) setTries((n) => n + 1);
                return;
            }
            if (next === null || next === open?.model) return;
            if (wanted !== undefined) {
                setPicked(wanted);
                rememberModel(wanted);
            }
            launch(next);
        },
        stop() {
            setRefused(null);
            void settle(async () => {
                await api.stopAssistant();
                return api.assistant();
            });
        },
        async explain(e) {
            const now = await refresh();
            const gone = now?.state === "off" && now.error === null && model !== null;
            if (!gone || !(e instanceof ApiError) || e.reason !== "assistant_off") {
                return assistantErrorText(e);
            }
            launch(model);
            return null;
        },
    };
}
