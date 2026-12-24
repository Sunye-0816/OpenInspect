// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页中间的图：画框、点轮廓、点选、选中目标拖动它或者它的点。滚轮按光标所在的地方缩放，按住空格或者中键
// 拖动挪图。改完一步（松开鼠标、收尾）才告诉外面。

import { type PointerEvent, type Ref, useEffect, useRef, useState } from "react";
import type { LabelObject } from "../api/types";
import { observeDeviceSize } from "../deviceSize";
import type { Rect } from "../annotate/assist";
import { drawScene, type Scene } from "../annotate/drawLabels";
import {
    dragHandle,
    type Handle,
    handlesOf,
    makeBox,
    moveObject,
    pickHandle,
    pickObject,
    removeVertex,
    type Size,
} from "../annotate/shapes";
import type { CanvasView } from "../annotate/useView";
import { toImage, toScreen } from "../annotate/view";

export type Tool = "select" | "box" | "polygon" | "assist" | "find";

// 离多近算点中、挪多远才算拖动（CSS 像素）。
const NEAR = 9;
const MOVED = 3;

type Drag =
    | { kind: "pan" }
    | { kind: "box" }
    | { kind: "move"; index: number; object: LabelObject }
    | { kind: "handle"; index: number; object: LabelObject; handle: Handle };

interface Props {
    ref: Ref<HTMLDivElement>;
    bitmap: ImageBitmap | null;
    view: CanvasView;
    objects: readonly LabelObject[];
    suggested: readonly number[] | undefined; // 自动标的、还没确认：每个目标有多大把握
    names: ReadonlyMap<number, string>;
    tool: Tool;
    classId: number | null; // 新画的算哪个类别；null：还没有类别，不能画
    selected: number | null;
    draft: readonly number[]; // 多边形点过的点
    // 用助手时：点过的点、拖的框，助手给的、还没收下的，和其中去掉的。
    assist: Pick<Scene, "prompt" | "proposals" | "dropped">;
    panning: boolean; // 按着空格
    onSelect(index: number | null): void;
    onAdd(object: LabelObject): void;
    onChange(index: number, object: LabelObject): void;
    onDraft(points: number[]): void;
    onFinish(): void; // 多边形收尾
    // 用助手的工具：点了一下（wanted 为 false 是点掉），拖了一个框。
    onPoint(x: number, y: number, wanted: boolean): void;
    onPromptBox(box: Rect): void;
}

export function AnnotateCanvas(props: Props) {
    const { bitmap, view, objects, names, tool, classId, selected, draft, panning } = props;
    const canvasRef = useRef<HTMLCanvasElement>(null);
    const boxRef = useRef<HTMLDivElement>(null);
    const [pixels, setPixels] = useState<Size>({ width: 0, height: 0 }); // 画布有几个设备像素
    const drag = useRef<
        (Drag & { id: number; x: number; y: number; far: boolean; on: ImageBitmap }) | null
    >(null);
    // 正在拖的目标现在的样子，和拖出来的框。
    const [moving, setMoving] = useState<{ index: number; object: LabelObject } | null>(null);
    const [rubber, setRubber] = useState<LabelObject | null>(null);
    const [cursor, setCursor] = useState<[number, number] | null>(null);
    const [dragging, setDragging] = useState(false);
    const assisting = tool === "assist" || tool === "find";
    const size: Size = bitmap ?? { width: 1, height: 1 };
    const image = (x: number, y: number) => toImage(view.view, view.box, x, y);

    const shown =
        moving === null ? objects : objects.map((o, i) => (i === moving.index ? moving.object : o));
    const active = selected === null ? undefined : shown[selected];
    // 顶点太密时不画中间的点，不然挡住了轮廓。
    const handles =
        tool !== "select" || active === undefined
            ? []
            : handlesOf(active).filter((h) => h.kind !== "middle" || spacing(active, h) > 28);

    function spacing(o: LabelObject, h: Handle): number {
        if (h.kind === "box") return Infinity;
        const flat = o.polygons[h.polygon] ?? [];
        const dx = (flat[h.index * 2] ?? 0) - h.x;
        const dy = (flat[h.index * 2 + 1] ?? 0) - h.y;
        return 2 * Math.hypot(dx, dy) * view.view.zoom;
    }

    const { setBox, zoom } = view;
    useEffect(() => {
        const box = boxRef.current;
        if (box === null) return;
        return observeDeviceSize(box, (width, height) => {
            setPixels({ width, height });
            setBox({ width: box.clientWidth, height: box.clientHeight });
        });
    }, [setBox]);

    // React 的 onWheel 是 passive 的，挡不住浏览器自己的缩放，所以自己加监听。
    useEffect(() => {
        const box = boxRef.current;
        if (box === null) return;
        function wheel(e: WheelEvent) {
            e.preventDefault();
            const rect = (e.currentTarget as HTMLElement).getBoundingClientRect();
            const delta = e.deltaMode === WheelEvent.DOM_DELTA_PIXEL ? e.deltaY : e.deltaY * 40;
            const factor = Math.min(Math.max(Math.exp(-delta * 0.002), 0.25), 4);
            zoom(factor, [e.clientX - rect.left, e.clientY - rect.top]);
        }
        box.addEventListener("wheel", wheel, { passive: false });
        return () => box.removeEventListener("wheel", wheel);
    }, [zoom]);

    useEffect(() => {
        const canvas = canvasRef.current;
        if (canvas === null || pixels.width === 0) return;
        // 改画布的分辨率和画在同一次里，不闪。
        if (canvas.width !== pixels.width || canvas.height !== pixels.height) {
            canvas.width = pixels.width;
            canvas.height = pixels.height;
        }
        const points = cursor === null ? draft : [...draft, ...cursor];
        const line = draft.length > 0 ? { points, closed: false } : rubberLine(rubber);
        drawScene(
            canvas,
            {
                bitmap,
                objects: shown,
                names,
                suggested: props.suggested,
                selected,
                handles,
                draft: classId === null || line === null ? null : { classId, ...line },
                ...props.assist,
            },
            view.view,
            view.box,
            pixels.width / view.box.width,
        );
        // 给端到端测试算位置。
        canvas.dataset.image = bitmap === null ? "" : `${bitmap.width}x${bitmap.height}`;
        canvas.dataset.zoom = String(view.view.zoom);
        canvas.dataset.cx = String(view.view.cx);
        canvas.dataset.cy = String(view.view.cy);
    });

    function at(e: PointerEvent): [number, number] {
        const rect = boxRef.current?.getBoundingClientRect();
        return [e.clientX - (rect?.left ?? 0), e.clientY - (rect?.top ?? 0)];
    }

    function point(x: number, y: number, wanted: boolean) {
        const [ix, iy] = image(x, y);
        const inside = ix >= 0 && iy >= 0 && ix < size.width && iy < size.height;
        if (inside && classId !== null) props.onPoint(ix, iy, wanted);
    }

    // 按下时要拖什么；不用拖的返回 null。
    function begin(e: PointerEvent, x: number, y: number): Drag | null {
        if (e.button === 1 || (e.button === 0 && panning)) return { kind: "pan" };
        const unwanted = assisting && (e.button === 2 || (e.button === 0 && e.altKey));
        if (unwanted) point(x, y, false);
        if (e.button !== 0 || unwanted) return null;
        const [ix, iy] = image(x, y);
        if (tool === "box" || assisting) return classId === null ? null : { kind: "box" };
        if (tool === "polygon") {
            if (classId === null) return null;
            const [fx, fy] = toScreen(view.view, view.box, draft[0] ?? 0, draft[1] ?? 0);
            if (draft.length >= 6 && Math.hypot(fx - x, fy - y) <= NEAR) props.onFinish();
            else props.onDraft([...draft, ix, iy]);
            return null;
        }
        const near = NEAR / view.view.zoom;
        const handle = pickHandle(handles, ix, iy, near);
        if (selected !== null && active !== undefined && handle !== null) {
            return { kind: "handle", index: selected, object: active, handle };
        }
        const index = pickObject(objects, ix, iy, near / 2);
        props.onSelect(index < 0 ? null : index);
        const object = objects[index];
        return object === undefined ? { kind: "pan" } : { kind: "move", index, object };
    }

    function down(e: PointerEvent<HTMLDivElement>) {
        if (bitmap === null || drag.current !== null) return;
        const [x, y] = at(e);
        const started = begin(e, x, y);
        if (started === null) return;
        e.currentTarget.setPointerCapture(e.pointerId);
        drag.current = { ...started, id: e.pointerId, x, y, far: false, on: bitmap };
        setDragging(true);
    }

    // 拖到 (x, y) 时目标的样子。
    function dragged(d: Drag & { x: number; y: number }, x: number, y: number): LabelObject | null {
        const [ix, iy] = image(x, y);
        const [sx, sy] = image(d.x, d.y);
        if (d.kind === "box") return makeBox(classId ?? 0, [sx, sy], [ix, iy], size);
        if (d.kind === "move") return moveObject(d.object, ix - sx, iy - sy, size);
        if (d.kind === "handle") return dragHandle(d.object, d.handle, ix, iy, size);
        return null;
    }

    // 按着鼠标的时候翻了图、删了或者撤销了这个目标：这一下不算，不然会改到别的上面。
    function stale(d: Drag & { on: ImageBitmap }): boolean {
        const target = d.kind === "move" || d.kind === "handle" ? d : null;
        return d.on !== bitmap || (target !== null && objects[target.index] !== target.object);
    }

    function move(e: PointerEvent) {
        const [x, y] = at(e);
        if (tool === "polygon" && draft.length > 0) setCursor(image(x, y));
        const d = drag.current;
        if (d === null || d.id !== e.pointerId) return;
        if (stale(d)) {
            setMoving(null);
            setRubber(null);
            return;
        }
        if (d.kind === "pan") {
            view.pan(x - d.x, y - d.y);
            drag.current = { ...d, x, y };
            return;
        }
        if (!d.far && Math.hypot(x - d.x, y - d.y) < MOVED) return;
        d.far = true;
        const object = dragged(d, x, y);
        if (d.kind === "box") setRubber(object);
        else if (object !== null) setMoving({ index: d.index, object });
    }

    function end(e: PointerEvent, commit: boolean) {
        const d = drag.current;
        if (d === null || d.id !== e.pointerId) return;
        drag.current = null;
        setDragging(false);
        setMoving(null);
        setRubber(null);
        if (stale(d)) return;
        if (commit && !d.far && d.kind === "box" && assisting) point(d.x, d.y, true);
        if (!commit || !d.far || d.kind === "pan") return;
        const object = dragged(d, ...at(e));
        if (object === null) return;
        if (d.kind === "box" && assisting) props.onPromptBox(object.box);
        else if (d.kind === "box") props.onAdd(object);
        else props.onChange(d.index, object);
    }

    function doubleClick(e: React.MouseEvent) {
        if (tool === "polygon") return props.onFinish();
        if (selected === null || active === undefined || tool !== "select") return;
        const rect = boxRef.current?.getBoundingClientRect();
        const [x, y] = image(e.clientX - (rect?.left ?? 0), e.clientY - (rect?.top ?? 0));
        const handle = pickHandle(handles, x, y, NEAR / view.view.zoom);
        if (handle?.kind !== "vertex") return;
        const object = removeVertex(active, handle.polygon, handle.index);
        if (object !== active) props.onChange(selected, object);
    }

    const drawing = tool !== "select" && classId !== null && !panning;
    return (
        <div
            ref={(node) => {
                boxRef.current = node;
                if (typeof props.ref === "function") props.ref(node);
                else if (props.ref !== null) props.ref.current = node;
            }}
            className={`annotate-canvas ${drawing ? "drawing" : ""} ${dragging ? "dragging" : ""}`}
            tabIndex={0}
            aria-label="要标注的图"
            onPointerDown={down}
            onPointerMove={move}
            onPointerUp={(e) => end(e, true)}
            onPointerCancel={(e) => end(e, false)}
            onPointerLeave={() => setCursor(null)}
            onDoubleClick={doubleClick}
            onContextMenu={(e) => {
                e.preventDefault();
                if (draft.length > 0) props.onDraft(draft.slice(0, -2));
            }}
        >
            <canvas ref={canvasRef} data-testid="annotate-image" />
        </div>
    );
}

function rubberLine(box: LabelObject | null): { points: number[]; closed: boolean } | null {
    if (box === null) return null;
    const [x, y, w, h] = box.box;
    return { points: [x, y, x + w, y, x + w, y + h, x, y + h], closed: true };
}
