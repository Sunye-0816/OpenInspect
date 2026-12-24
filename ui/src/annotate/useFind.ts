// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 找相同的：框住一两个，助手把同一张图里一样的都找出来。人去掉找错的，再一起收下。

import { useEffect, useMemo, useRef, useState } from "react";
import { api } from "../api/client";
import type { LabelObject, Outline } from "../api/types";
import { contains, isMarked, type Rect } from "./assist";
import type { Assistant } from "./useAssistant";
import { type AssistTarget, usePrepared } from "./usePrepared";

// 松一点找，再按“要多像”挑：拖滑块不用重新算。
const LOOSEST = 0.3;
const DEFAULT_THRESHOLD = 0.5;
const MAX_BOXES = 20;

export interface FindTool {
    boxes: readonly Rect[]; // 框住的样子
    found: readonly Outline[]; // 够像的，标过的不算
    dropped: ReadonlySet<Outline>; // 其中去掉的
    kept: readonly Outline[];
    threshold: number;
    setThreshold(value: number): void;
    onlyVisible: boolean; // 只找屏幕上这一块
    setOnlyVisible(value: boolean): void;
    busy: boolean;
    done: boolean; // 找完了
    message: string | null;
    box(box: Rect): void;
    toggle(outline: Outline): void;
    back(): void; // 去掉最后一个框
    clear(): void;
}

// visible：屏幕上看得见的那一块，差不多是整张图时为 null。
export function useFind(
    active: boolean,
    assistant: Assistant,
    target: AssistTarget,
    visible: Rect | null,
    marked: readonly LabelObject[],
): FindTool {
    const { dataset, path } = target;
    const [asking, setAsking] = useState<{ region: Rect | null; boxes: Rect[] } | null>(null);
    const [results, setResults] = useState<Outline[] | null>(null);
    const [dropped, setDropped] = useState<ReadonlySet<Outline>>(new Set());
    const [threshold, setThreshold] = useState(DEFAULT_THRESHOLD);
    const [onlyVisible, setOnlyVisible] = useState(false);
    const [busy, setBusy] = useState(false);
    const [message, setMessage] = useState<string | null>(null);
    const latest = useRef(assistant);
    latest.current = assistant;
    const ready = active && assistant.state === "ready";
    const region = onlyVisible ? visible : null;
    const regionFor = usePrepared(ready, target, region, asking === null);

    function clear() {
        setAsking(null);
        setResults(null);
        setDropped(new Set());
        setMessage(null);
        setBusy(false);
    }

    useEffect(clear, [dataset, path, active]);

    useEffect(() => {
        if (!ready || path === null || asking === null) return;
        let cancelled = false;
        setBusy(true);
        api.findAlike({ dataset, image: path, ...asking, threshold: LOOSEST }).then(
            ({ objects }) => {
                if (cancelled) return;
                setBusy(false);
                setResults(objects);
                setDropped(new Set());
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
    }, [ready, dataset, path, asking]);

    const found = useMemo(
        () => (results ?? []).filter((o) => o.score >= threshold && !isMarked(o.box, marked)),
        [results, threshold, marked],
    );
    const kept = useMemo(() => found.filter((o) => !dropped.has(o)), [found, dropped]);

    return {
        boxes: asking?.boxes ?? [],
        found,
        dropped,
        kept,
        threshold,
        setThreshold,
        onlyVisible,
        setOnlyVisible(value) {
            clear();
            setOnlyVisible(value);
        },
        busy,
        done: results !== null && !busy,
        message,
        box(box) {
            setMessage(null);
            // 再框的在别的地方时，那边也要看，就换成整张图。
            const boxes = [...(asking?.boxes ?? []), box].slice(-MAX_BOXES);
            const at = asking === null ? regionFor(box) : asking.region;
            setAsking({ region: contains(at, box) ? at : null, boxes });
            assistant.start();
        },
        toggle(outline) {
            const next = new Set(dropped);
            if (!next.delete(outline)) next.add(outline);
            setDropped(next);
        },
        back() {
            if (asking === null || asking.boxes.length <= 1) clear();
            else setAsking({ ...asking, boxes: asking.boxes.slice(0, -1) });
        },
        clear,
    };
}
