// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 点选：点一下目标，助手给出轮廓；再点几下补上、去掉，收下以前都能改。

import { useEffect, useRef, useState } from "react";
import { api } from "../api/client";
import type { Outline } from "../api/types";
import { askable, extendRegion, type Prompt, type Rect, undoPrompt } from "./assist";
import type { Assistant } from "./useAssistant";
import { type AssistTarget, usePrepared } from "./usePrepared";

export interface OutlineTool {
    prompt: Prompt | null;
    outline: Outline | null; // 助手给的，还没收下
    busy: boolean;
    message: string | null;
    point(x: number, y: number, wanted: boolean): void;
    box(box: Rect): void;
    back(): void; // 退回一步
    clear(): void;
}

// visible：屏幕上看得见的那一块，差不多是整张图时为 null。
export function useOutline(
    active: boolean,
    assistant: Assistant,
    target: AssistTarget,
    visible: Rect | null,
): OutlineTool {
    const { dataset, path } = target;
    const [prompt, setPrompt] = useState<Prompt | null>(null);
    const [outline, setOutline] = useState<Outline | null>(null);
    const [busy, setBusy] = useState(false);
    const [message, setMessage] = useState<string | null>(null);
    const latest = useRef(assistant);
    latest.current = assistant;
    const ready = active && assistant.state === "ready";
    const regionFor = usePrepared(ready, target, visible, prompt === null);

    function clear() {
        setPrompt(null);
        setOutline(null);
        setMessage(null);
        setBusy(false);
    }

    useEffect(clear, [dataset, path, active]);

    useEffect(() => {
        if (!ready || path === null || !askable(prompt)) return;
        let cancelled = false;
        setBusy(true);
        api.segment({ dataset, image: path, ...prompt }).then(
            ({ object }) => {
                if (cancelled) return;
                setBusy(false);
                setOutline(object);
                setMessage(object === null ? "这里没找出目标，换个地方点，或者拖一个框" : null);
            },
            async (e: unknown) => {
                const text = await latest.current.explain(e);
                if (cancelled) return;
                setBusy(false);
                setMessage(text);
            },
        );
        return () => {
            cancelled = true;
        };
    }, [ready, dataset, path, prompt]);

    function ask(next: Prompt) {
        setMessage(null);
        setPrompt(next);
        assistant.start();
    }

    return {
        prompt,
        outline,
        busy,
        message,
        point(x, y, wanted) {
            if (prompt === null && !wanted) return; // 先要有目标，才说哪里不要
            const at: Rect = [x, y, 0, 0];
            ask({
                region: prompt === null ? regionFor(at) : extendRegion(prompt.region, at, visible),
                points: [...(prompt?.points ?? []), [x, y, wanted ? 1 : 0]],
                box: prompt?.box ?? null,
            });
        },
        box(box) {
            setOutline(null);
            ask({ region: regionFor(box), points: [], box });
        },
        back() {
            if (prompt === null) return;
            const less = undoPrompt(prompt);
            if (askable(less)) setPrompt(less);
            else clear();
        },
        clear,
    };
}
