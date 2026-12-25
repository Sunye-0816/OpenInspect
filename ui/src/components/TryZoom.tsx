// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 放大看试跑的图：铺满窗口的对话框。先用面板里的小图，同时取原图（长边最多 4096，再大的服务按整数倍缩小），
// 结果照样按原图坐标画在上面。滚轮按光标所在的地方放大缩小，按住拖动挪图；“适应窗口”“原图大小”和放大、缩小
// 按钮（键盘 + - 0 1 也行）；Esc 或“关闭”回到面板。放大到一个图像素占两个以上屏幕像素时不做平滑，看得清每个像素。

import { type ReactNode, useEffect, useLayoutEffect, useMemo, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import { observeDeviceSize } from "../deviceSize";
import { type DecodedImage, downscaleFactor } from "../live/oiim";
import { drawShapes, type Shape } from "../live/overlay";
import { imageCanvas } from "./TryImageView";

// 服务给的图长边最多这么大（接口文档第 5 节 max_side）。
const MAX_SIDE = 4096;
// 最多放大到一个原图像素占这么多个屏幕像素（CSS 像素）；最多缩小到适应窗口的一半。
const MAX_ZOOM = 32;
// 按钮和键盘一次放大、缩小多少；滚轮一次最多多少。
const STEP = 1.5;
const MAX_WHEEL_STEP = 4;

interface Props {
    title: string;
    // 面板里的图：原图取来之前先画它。
    image: DecodedImage;
    // 按长边不超过 maxSide 取这张图。
    load(maxSide: number): Promise<DecodedImage>;
    shapes: readonly Shape[];
    // 工具栏里再放的东西（“图上画”的开关）。
    children?: ReactNode;
    onOffline?: (v: boolean) => void;
    onClose(): void;
}

// 看哪里：zoom 是一个原图像素占多少个屏幕像素（CSS 像素），(cx, cy) 是框中心对着的原图坐标。
interface View {
    zoom: number;
    cx: number;
    cy: number;
}

// 框的大小：画布按设备像素，算位置按 CSS 像素。
interface BoxSize {
    width: number;
    height: number;
    cssWidth: number;
    cssHeight: number;
}

function clamp(v: number, lo: number, hi: number): number {
    return Math.min(Math.max(v, lo), hi);
}

function errorText(e: unknown): string {
    return e instanceof ApiError ? describeError(e) : String(e);
}

export function TryZoom({ title, image, load, shapes, children, onClose, onOffline }: Props) {
    const dialog = useRef<HTMLDialogElement>(null);
    const boxRef = useRef<HTMLDivElement>(null);
    const canvasRef = useRef<HTMLCanvasElement>(null);
    const { source_width: sw, source_height: sh } = image.header;
    const [full, setFull] = useState<DecodedImage | null>(null);
    const [fullError, setFullError] = useState<string | null>(null);
    const shown = full ?? image;
    const source = useMemo(() => imageCanvas(shown), [shown]);
    const [size, setSize] = useState<BoxSize | null>(null);
    // 自己挪过、缩放过的地方；null 时适应窗口（窗口变了跟着变）。
    const [view, setView] = useState<View | null>(null);
    // 按住拖动挪图。
    const drag = useRef<{ id: number; x: number; y: number } | null>(null);
    const [dragging, setDragging] = useState(false);
    // 面板里的图不是原图大小时取原图。
    const side = Math.min(MAX_SIDE, Math.max(sw, sh));
    const needFull = Math.max(image.header.width, image.header.height) < side;

    const fit =
        size === null || size.cssWidth <= 0 || size.cssHeight <= 0
            ? 1
            : Math.min(size.cssWidth / sw, size.cssHeight / sh);
    const fitView: View = { zoom: fit, cx: sw / 2, cy: sh / 2 };
    const current: View = view ?? fitView;

    // 记录图放大到 1:1 后只取当前可见像素。每块不超过接口的 1048576 像素。
    const { record, input } = image.header;
    const [tiles, setTiles] = useState<{ x: number; y: number; canvas: HTMLCanvasElement }[]>([]);
    const [regionError, setRegionError] = useState("");
    const { zoom, cx, cy } = current;
    useEffect(() => {
        if (record === undefined || !size || zoom < 1 || dragging) return;
        const dx = size.cssWidth / (2 * zoom),
            dy = size.cssHeight / (2 * zoom);
        const right = Math.min(sw, Math.ceil(cx + dx)),
            bottom = Math.min(sh, Math.ceil(cy + dy));
        let cancelled = false;
        async function fetchVisible(id: number) {
            const visible = [];
            for (let y = Math.max(0, Math.floor(cy - dy)); y < bottom; y += 1024) {
                for (let x = Math.max(0, Math.floor(cx - dx)); x < right; x += 1024) {
                    const part = await api.recordRegion(
                        id,
                        x,
                        y,
                        Math.min(1024, right - x),
                        Math.min(1024, bottom - y),
                        input,
                    );
                    if (cancelled) return;
                    const h = part.header;
                    if (
                        h.record !== id ||
                        h.input !== input ||
                        h.type !== "region" ||
                        h.source_width !== sw ||
                        h.source_height !== sh
                    )
                        throw new Error("原图局部和记录不符");
                    visible.push({ x: h.x, y: h.y, canvas: imageCanvas(part) });
                }
            }
            setRegionError("");
            setTiles(visible);
        }
        const timer = window.setTimeout(() => {
            void fetchVisible(record).catch((e: unknown) => {
                if (cancelled) return;
                setTiles([]);
                if (e instanceof ApiError && e.reason === "records_unavailable") onOffline?.(true);
                setRegionError(errorText(e));
            });
        }, 80);
        return () => {
            cancelled = true;
            clearTimeout(timer);
        };
    }, [record, input, size, zoom, cx, cy, dragging, sw, sh, onOffline]);

    // 事件里要用最新的（一帧里来好几个滚轮、拖动事件时，按上一个改完的再改）。
    const latest = useRef({ size, fitView });
    latest.current = { size, fitView };

    // 缩放不出范围，中心不出图（图最多挪到边上）。
    function settle(v: View): View {
        const fitZoom = latest.current.fitView.zoom;
        return {
            zoom: clamp(v.zoom, Math.min(fitZoom / 2, 1), Math.max(fitZoom, MAX_ZOOM)),
            cx: clamp(v.cx, 0, sw),
            cy: clamp(v.cy, 0, sh),
        };
    }

    function change(update: (v: View) => View) {
        setView((prev) => settle(update(prev ?? latest.current.fitView)));
    }

    // 按框里的 (mx, my)（CSS 像素）放大 factor 倍，光标下面那一点不动。
    function zoomAt(factor: number, mx: number, my: number) {
        const size = latest.current.size;
        if (size === null) return;
        const ox = mx - size.cssWidth / 2;
        const oy = my - size.cssHeight / 2;
        change((v) => {
            const zoom = settle({ ...v, zoom: v.zoom * factor }).zoom;
            return { zoom, cx: v.cx + ox / v.zoom - ox / zoom, cy: v.cy + oy / v.zoom - oy / zoom };
        });
    }

    function zoomBy(factor: number) {
        const size = latest.current.size;
        if (size !== null) zoomAt(factor, size.cssWidth / 2, size.cssHeight / 2);
    }

    // 打开时用模态对话框（焦点留在里面，Esc 触发 cancel）；关掉时浏览器把焦点还给打开它的按钮。
    useLayoutEffect(() => {
        const d = dialog.current;
        if (d === null) return;
        if (!d.open) d.showModal();
        return () => d.close();
    }, []);

    useEffect(() => {
        if (!needFull) return;
        let cancelled = false;
        load(side).then(
            (big) => {
                if (!cancelled) setFull(big);
            },
            (e: unknown) => {
                if (cancelled) return;
                if (e instanceof ApiError && e.reason === "records_unavailable") onOffline?.(true);
                setFullError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [needFull, load, side, onOffline]);

    useEffect(() => {
        const box = boxRef.current;
        if (box === null) return;
        return observeDeviceSize(box, (width, height) =>
            setSize({ width, height, cssWidth: box.clientWidth, cssHeight: box.clientHeight }),
        );
    }, []);

    // 滚轮缩放：React 的 onWheel 是 passive 的，挡不住页面滚动和浏览器缩放，自己加监听。
    useEffect(() => {
        const box = boxRef.current;
        if (box === null) return;
        function wheel(e: WheelEvent) {
            e.preventDefault();
            const rect = (e.currentTarget as HTMLElement).getBoundingClientRect();
            const delta = e.deltaMode === WheelEvent.DOM_DELTA_PIXEL ? e.deltaY : e.deltaY * 40;
            const factor = clamp(Math.exp(-delta * 0.002), 1 / MAX_WHEEL_STEP, MAX_WHEEL_STEP);
            zoomAt(factor, e.clientX - rect.left, e.clientY - rect.top);
        }
        box.addEventListener("wheel", wheel, { passive: false });
        return () => box.removeEventListener("wheel", wheel);
        // zoomAt 只读 latest 里最新的，不用跟着换。
    }, []);

    // 画：改画布的分辨率和画在同一次里，不闪。
    useEffect(() => {
        const canvas = canvasRef.current;
        if (canvas === null || size === null) return;
        if (canvas.width !== size.width || canvas.height !== size.height) {
            canvas.width = size.width;
            canvas.height = size.height;
        }
        const ctx = canvas.getContext("2d");
        if (ctx === null) return;
        ctx.clearRect(0, 0, canvas.width, canvas.height);
        const ratio = size.cssWidth > 0 ? size.width / size.cssWidth : 1;
        const k = current.zoom * ratio; // 一个原图像素占多少个画布像素
        const x = canvas.width / 2 - current.cx * k;
        const y = canvas.height / 2 - current.cy * k;
        // 服务按整数倍 factor 缩小（1 个缩小图像素盖 factor 个原图像素）；裁到 sw × sh 以内免得末块超出原图边界。
        const factor = downscaleFactor(shown.header);
        const fx = 1 / factor;
        const fy = 1 / factor;
        const ix0 = Math.max(0, Math.floor((-x / k) * fx));
        const iy0 = Math.max(0, Math.floor((-y / k) * fy));
        const ix1 = Math.min(source.width, Math.ceil(((canvas.width - x) / k) * fx));
        const iy1 = Math.min(source.height, Math.ceil(((canvas.height - y) / k) * fy));
        ctx.imageSmoothingEnabled = k / fx < 2;
        if (ix1 > ix0 && iy1 > iy0) {
            ctx.save();
            ctx.beginPath();
            ctx.rect(x, y, sw * k, sh * k);
            ctx.clip();
            ctx.drawImage(
                source,
                ix0,
                iy0,
                ix1 - ix0,
                iy1 - iy0,
                x + (ix0 / fx) * k,
                y + (iy0 / fy) * k,
                ((ix1 - ix0) / fx) * k,
                ((iy1 - iy0) / fy) * k,
            );
            ctx.restore();
        }
        canvas.dataset.region = "";
        if (current.zoom >= 1 && tiles.length) {
            ctx.imageSmoothingEnabled = false;
            for (const tile of tiles)
                ctx.drawImage(
                    tile.canvas,
                    x + tile.x * k,
                    y + tile.y * k,
                    tile.canvas.width * k,
                    tile.canvas.height * k,
                );
            canvas.dataset.region = String(record);
        }
        drawShapes(ctx, shapes, { x, y, scaleX: k, scaleY: k }, ratio);
        // 给端到端测试算位置。
        canvas.dataset.image = `${source.width}x${source.height}`;
        canvas.dataset.shapes = String(shapes.length);
        canvas.dataset.zoom = String(current.zoom);
        canvas.dataset.cx = String(current.cx);
        canvas.dataset.cy = String(current.cy);
    }, [
        size,
        source,
        shown.header,
        shapes,
        tiles,
        record,
        current.zoom,
        current.cx,
        current.cy,
        sw,
        sh,
    ]);

    function endDrag() {
        drag.current = null;
        setDragging(false);
    }

    return (
        <dialog
            ref={dialog}
            className="try-zoom"
            aria-label={`放大看：${title}`}
            onCancel={(e) => {
                e.preventDefault();
                onClose();
            }}
            onClose={onClose}
            // 对话框在试跑面板里面，拖到它上面的文件别冒泡到面板当成样图传；也不让浏览器打开文件。
            onDragOver={(e) => {
                e.stopPropagation();
                e.preventDefault();
                e.dataTransfer.dropEffect = "none";
            }}
            onDrop={(e) => {
                e.stopPropagation();
                e.preventDefault();
            }}
            onKeyDown={(e) => {
                if (e.ctrlKey || e.metaKey || e.altKey) return;
                if (e.key === "+" || e.key === "=") zoomBy(STEP);
                else if (e.key === "-") zoomBy(1 / STEP);
                else if (e.key === "0") setView(null);
                else if (e.key === "1") change((v) => ({ ...v, zoom: 1 }));
                else return;
                e.preventDefault();
            }}
            data-testid="try-zoom"
        >
            <div className="try-zoom-bar">
                <strong>{title}</strong>
                <button type="button" onClick={() => setView(null)} title="键盘 0">
                    适应窗口
                </button>
                <button
                    type="button"
                    onClick={() => change((v) => ({ ...v, zoom: 1 }))}
                    title="一个原图像素占一个屏幕像素（键盘 1）"
                >
                    原图大小
                </button>
                <button
                    type="button"
                    aria-label="缩小"
                    title="缩小（键盘 -）"
                    onClick={() => zoomBy(1 / STEP)}
                >
                    −
                </button>
                <span className="try-zoom-level" data-testid="try-zoom-level">
                    {Math.round(current.zoom * 100)}%
                </span>
                <button
                    type="button"
                    aria-label="放大"
                    title="放大（键盘 +）"
                    onClick={() => zoomBy(STEP)}
                >
                    +
                </button>
                {children}
                {needFull && full === null && fullError === null && (
                    <span className="try-zoom-note" data-testid="try-zoom-loading">
                        正在取原图…
                    </span>
                )}
                {regionError && current.zoom >= 1 && (
                    <span className="try-zoom-note error">读取原图局部失败，{regionError}</span>
                )}
                {fullError !== null && (
                    <span className="try-zoom-note error" data-testid="try-zoom-error">
                        取原图出错：{fullError}，先看面板里的小图。
                    </span>
                )}
                <button type="button" className="try-zoom-close" onClick={onClose}>
                    关闭
                </button>
            </div>
            <div
                ref={boxRef}
                className={dragging ? "try-zoom-view dragging" : "try-zoom-view"}
                title="滚轮放大缩小，按住拖动"
                onPointerDown={(e) => {
                    if (e.button !== 0) return;
                    e.currentTarget.setPointerCapture(e.pointerId);
                    drag.current = { id: e.pointerId, x: e.clientX, y: e.clientY };
                    setDragging(true);
                }}
                onPointerMove={(e) => {
                    const d = drag.current;
                    if (d === null || d.id !== e.pointerId) return;
                    const dx = e.clientX - d.x;
                    const dy = e.clientY - d.y;
                    drag.current = { ...d, x: e.clientX, y: e.clientY };
                    change((v) => ({ ...v, cx: v.cx - dx / v.zoom, cy: v.cy - dy / v.zoom }));
                }}
                onPointerUp={(e) => {
                    if (drag.current?.id === e.pointerId) endDrag();
                }}
                onPointerCancel={endDrag}
            >
                <canvas ref={canvasRef} data-testid="try-zoom-image" />
            </div>
        </dialog>
    );
}
