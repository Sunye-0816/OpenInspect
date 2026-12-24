// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 正在标的这张图：图和标注一起读，改动能撤销、自动存。

import { useEffect, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { ImageLabels } from "../api/types";
import { type History, record, startHistory } from "../flow/history";
import { BadImageError, type ImageSource } from "./imageSource";
import { LabelSaver, type Marks, NOT_LABELED, type SaveState } from "./labelSaver";

export const errorText = (e: unknown) =>
    e instanceof ApiError ? describeError(e) : e instanceof BadImageError ? e.message : String(e);

export interface EditedImage {
    bitmap: ImageBitmap | null; // 图和标注都读到了才有
    history: History<Marks>;
    saving: SaveState;
    error: string | null; // 图或者标注没读到
    change(after: Marks): void;
    // 撤销、重做。
    travel(to: History<Marks>): void;
    // 马上存，都存上了返回 true。
    flush(): Promise<boolean>;
    // 别人改过这张图，还是用自己的。
    overwrite(): void;
    // 没存上的不要了。
    discard(): void;
    // 重新读这张图的标注。
    reload(): void;
}

function marksOf(labels: ImageLabels): Marks {
    const objects = labels.objects.map(({ class_id, box, polygons }) => ({
        class_id,
        box,
        polygons,
    }));
    if (labels.state === "suggested") {
        return { objects, none: false, suggested: labels.objects.map((o) => o.score ?? 0) };
    }
    return { objects, none: labels.state === "labeled" && objects.length === 0 };
}

// 一张图的读写。又改成一个目标都没有、也没说是良品图时，改回没标。确认以后又撤销的也是：没人确认过的不能当成标好的。
function labelIo(dataset: string, path: string, size: { width: number; height: number }) {
    const revision = async () => (await api.labels(dataset, path)).revision;
    return {
        revision,
        async save({ objects, none, suggested }: Marks, base: string) {
            if (suggested === undefined && (objects.length > 0 || none)) {
                return (await api.putLabels(dataset, path, { ...size, objects }, base)).revision;
            }
            // 删标注的接口不带版本，先看一眼，别把别人刚标的清掉。
            if ((await revision()) !== base) {
                throw new ApiError(
                    412,
                    "FailedPrecondition",
                    "revision_mismatch",
                    "labels changed",
                );
            }
            await api.deleteLabels(dataset, path);
            return revision();
        },
    };
}

// onSaved 要一直是同一个函数，不然会重新读图。
export function useImageLabels(
    source: ImageSource,
    dataset: string,
    path: string | null,
    onSaved: (path: string, before: Marks, after: Marks) => void,
): EditedImage {
    const [bitmap, setBitmap] = useState<ImageBitmap | null>(null);
    const [history, setHistory] = useState<History<Marks>>(startHistory(NOT_LABELED));
    const [saving, setSaving] = useState<SaveState>({ state: "saved" });
    const [error, setError] = useState<string | null>(null);
    const [loads, setLoads] = useState(0); // 加一就重新读
    const saver = useRef<LabelSaver | null>(null);

    useEffect(() => {
        if (path === null) return;
        let cancelled = false;
        setBitmap(null);
        setError(null);
        Promise.all([source.get(path), api.labels(dataset, path)]).then(
            ([image, labels]) => {
                if (cancelled) return;
                let before = marksOf(labels);
                const io = labelIo(dataset, path, { width: image.width, height: image.height });
                saver.current = new LabelSaver(io, labels.revision, setSaving, (after) => {
                    onSaved(path, before, after);
                    before = after;
                });
                setHistory(startHistory(before));
                setSaving({ state: "saved" });
                setBitmap(image);
            },
            (e: unknown) => {
                if (!cancelled) setError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
            // 翻图前已经存过了；登录失效这类直接离开的，尽量再存一次。
            void saver.current?.flush();
            saver.current = null;
        };
    }, [source, dataset, path, loads, onSaved]);

    useEffect(() => {
        const warn = (e: BeforeUnloadEvent) => {
            if (saver.current?.unsaved === true) e.preventDefault();
        };
        window.addEventListener("beforeunload", warn);
        return () => window.removeEventListener("beforeunload", warn);
    }, []);

    function travel(to: History<Marks>) {
        if (to === history) return;
        setHistory(to);
        saver.current?.change(to.present);
    }

    return {
        bitmap,
        history,
        saving,
        error,
        change: (after) => travel(record(history, after)),
        travel,
        flush: async () => (await saver.current?.flush()) ?? true,
        overwrite: () => void saver.current?.overwrite(),
        discard: () => saver.current?.discard(),
        reload: () => setLoads((n) => n + 1),
    };
}
