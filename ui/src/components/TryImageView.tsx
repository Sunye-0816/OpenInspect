// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 试跑用的图，试跑结果画在上面（和运行画面一样的叠加：drawPreview）。画布绝对定位铺满外面的框，分辨率跟着框走
// （按设备像素）；图按比例缩放、居中，结果按原图坐标换算到画布上。右上角的“放大”（或者双击）铺满窗口看。

import { useEffect, useMemo, useRef } from "react";
import { observeDeviceSize } from "../deviceSize";
import { type DecodedImage, toRgba } from "../live/oiim";
import type { Shape } from "../live/overlay";
import { drawPreview, type PreviewImage } from "../live/previewStore";

interface Props {
    image: DecodedImage | null;
    shapes: readonly Shape[];
    // 点“放大”或者双击图时调；没有时不能放大。
    onZoom?(): void;
}

// 图的像素先放进一张和它一样大的画布，画的时候再缩放。
export function imageCanvas(image: DecodedImage): HTMLCanvasElement {
    const { width, height } = image.header;
    const canvas = document.createElement("canvas");
    canvas.width = width;
    canvas.height = height;
    canvas.getContext("2d")?.putImageData(new ImageData(toRgba(image), width, height), 0, 0);
    return canvas;
}

// 画好以后在画布上记下画的是多大的图、画了几个结果（给端到端测试看）。
function draw(canvas: HTMLCanvasElement, frame: PreviewImage | null): void {
    drawPreview(canvas, frame);
    canvas.dataset.image = frame === null ? "" : `${frame.header.width}x${frame.header.height}`;
    canvas.dataset.shapes = String(frame?.shapes?.length ?? 0);
}

export function TryImageView({ image, shapes, onZoom }: Props) {
    const boxRef = useRef<HTMLDivElement>(null);
    const canvasRef = useRef<HTMLCanvasElement>(null);
    const source = useMemo(() => (image === null ? null : imageCanvas(image)), [image]);
    const frame = useMemo(
        (): PreviewImage | null =>
            image === null || source === null
                ? null
                : { header: image.header, bitmap: source, shapes },
        [image, source, shapes],
    );
    const latest = useRef(frame);
    latest.current = frame;

    // 框的大小变了：改画布的分辨率，重画（改分辨率会清空画布）。
    useEffect(() => {
        const box = boxRef.current;
        const canvas = canvasRef.current;
        if (box === null || canvas === null) return;
        return observeDeviceSize(box, (width, height) => {
            if (canvas.width === width && canvas.height === height) return;
            canvas.width = width;
            canvas.height = height;
            draw(canvas, latest.current);
        });
    }, []);

    useEffect(() => {
        const canvas = canvasRef.current;
        if (canvas !== null) draw(canvas, frame);
    }, [frame]);

    return (
        <div className="try-view" ref={boxRef} onDoubleClick={image === null ? undefined : onZoom}>
            <canvas ref={canvasRef} data-testid="try-image" />
            {image !== null && onZoom !== undefined && (
                <button
                    type="button"
                    className="try-zoom-open"
                    title="铺满窗口看，能放大（也可以双击图）"
                    onClick={onZoom}
                    data-testid="try-zoom-open"
                >
                    放大
                </button>
            )}
        </div>
    );
}
