// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页用助手的两个工具合在一起：点选（assist）和找相同（find）。页面只管把点、框交给它，画出它给的，收下。

import { useMemo } from "react";
import type { LabelObject, Outline } from "../api/types";
import { type Rect, visibleRegion } from "./assist";
import type { Scene } from "./drawLabels";
import { pickObject } from "./shapes";
import { type Assistant, useAssistant } from "./useAssistant";
import { type FindTool, useFind } from "./useFind";
import { useOutline } from "./useOutline";
import type { AssistTarget } from "./usePrepared";
import type { CanvasView } from "./useView";

export interface Assist {
    tool: "assist" | "find" | null; // 现在用的是哪个
    assistant: Assistant;
    find: FindTool;
    pending: boolean; // 点过、框过，还没收下
    busy: boolean;
    kept: readonly LabelObject[]; // 收下的话加上这些
    text: string; // 现在怎么样了
    scene: Pick<Scene, "prompt" | "proposals" | "dropped">;
    point(x: number, y: number, wanted: boolean): void;
    box(box: Rect): void;
    back(): void;
    clear(): void;
}

// tool 是标注页现在的工具；classId 是收下以后算哪个类别，还没有类别时为 null，不能用。
export function useAssist(
    tool: string,
    classId: number | null,
    target: AssistTarget,
    view: CanvasView,
    marked: readonly LabelObject[],
): Assist {
    const active = tool === "assist" || tool === "find" ? tool : null;
    const assistant = useAssistant(active === null ? null : active === "find" ? "find" : "outline");
    const { image } = target;
    const visible = image === null ? null : visibleRegion(view.view, view.box, image);
    const usable = classId !== null;
    const outlining = useOutline(usable && active === "assist", assistant, target, visible);
    const find = useFind(usable && active === "find", assistant, target, visible, marked);

    const { found, kept: keptFound, dropped } = find;
    const { outline } = outlining;
    const [kept, gone] = useMemo(() => {
        const label = ({ box, polygons }: Outline): LabelObject => ({
            class_id: classId ?? 0,
            box,
            polygons,
        });
        if (active !== "find") return [outline === null ? [] : [label(outline)], []];
        return [keptFound.map(label), found.filter((o) => dropped.has(o)).map(label)];
    }, [active, classId, outline, found, keptFound, dropped]);

    const current = active === "find" ? find : outlining;
    const pending = active === "find" ? find.boxes.length > 0 : outlining.prompt !== null;

    function text(): string {
        if (current.message !== null) return current.message;
        if (current.busy) return "正在算…";
        if (active === "find" && find.done) {
            if (found.length === 0) return "没找到别的，往“宽松”拖一点，或者再框一个样子";
            return `找到 ${found.length} 个，点一下去掉不对的`;
        }
        if (kept.length > 0) return "对了就收下，不对接着点";
        return assistant.error === null ? "正在打开标注助手…" : "标注助手没打开";
    }

    return {
        tool: active,
        assistant,
        find,
        pending,
        busy: current.busy,
        kept,
        text: text(),
        scene: {
            prompt: {
                points: outlining.prompt?.points ?? [],
                boxes: outlining.prompt?.box ? [outlining.prompt.box] : find.boxes,
            },
            proposals: kept,
            dropped: gone,
        },
        point(x, y, wanted) {
            if (active === "assist") return outlining.point(x, y, wanted);
            const labels = found.map(({ box, polygons }) => ({ class_id: 0, box, polygons }));
            const hit = found[pickObject(labels, x, y, 4 / view.view.zoom)];
            if (hit !== undefined) find.toggle(hit);
        },
        box: current.box,
        back: current.back,
        clear: current.clear,
    };
}
