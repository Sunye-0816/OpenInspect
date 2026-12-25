// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 教字模的对话框里的图：只画有字的那一块，每个字框起来，上面写着它是什么。图按原图坐标取，长边最多 4096。

import { useEffect, useMemo, useRef, useState } from "react";
import { ApiError, describeError } from "../api/errors";
import type { FoundChar } from "../flow/teach";
import { type DecodedImage, downscaleFactor } from "../live/oiim";
import { drawShapes, type Point, type Shape } from "../live/overlay";
import { loadTryImage, type TryImage } from "../tryImages";
import { imageCanvas } from "./TryImageView";

const MAX_SIDE = 4096;
// 画出来最多这么大（CSS 像素）。
const VIEW_WIDTH = 820;
const VIEW_HEIGHT = 240;
// 小字最多放大到一个原图像素占这么多个 CSS 像素。
const MAX_SCALE = 6;

interface Area {
    x: number;
    y: number;
    width: number;
    height: number;
}

function outline(shape: Shape): Point[] {
    if (shape.kind === "polygon") return shape.points;
    if (shape.kind !== "contours") return [];
    return shape.rings.flatMap((ring) =>
        ring.flatMap((x, i) => (i % 2 === 0 ? [{ x, y: ring[i + 1] ?? 0 }] : [])),
    );
}

// 所有的字占的地方，四周多留一点（上面要写字）；没有字时是整张图。
function textArea(shapes: readonly Shape[], width: number, height: number): Area {
    const points = shapes.flatMap(outline);
    if (points.length === 0) return { x: 0, y: 0, width, height };
    const xs = points.map((p) => p.x);
    const ys = points.map((p) => p.y);
    const margin = 0.1 * (Math.max(...ys) - Math.min(...ys)) + 20;
    const left = Math.max(0, Math.min(...xs) - margin);
    const top = Math.max(0, Math.min(...ys) - margin);
    return {
        x: left,
        y: top,
        width: Math.min(width, Math.max(...xs) + margin) - left,
        height: Math.min(height, Math.max(...ys) + margin) - top,
    };
}

interface Props {
    station: string;
    image: TryImage;
    input?: string;
    chars: readonly FoundChar[];
    // 每个字现在写的是什么，和 chars 一一对应。
    texts: readonly string[];
}

export function TeachImage({ station, image, chars, texts, input }: Props) {
    const ref = useRef<HTMLCanvasElement>(null);
    const [picture, setPicture] = useState<DecodedImage | null>(null);
    const [error, setError] = useState<string | null>(null);
    useEffect(() => {
        let cancelled = false;
        loadTryImage(station, image.ref, MAX_SIDE, input).then(
            (p) => {
                if (!cancelled) setPicture(p);
            },
            (e: unknown) => {
                if (!cancelled) setError(e instanceof ApiError ? describeError(e) : String(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [station, image, input]);
    const source = useMemo(() => (picture === null ? null : imageCanvas(picture)), [picture]);

    useEffect(() => {
        const canvas = ref.current;
        const ctx = canvas?.getContext("2d");
        if (canvas === null || ctx == null || picture === null || source === null) return;
        const { source_width, source_height } = picture.header;
        const shapes = chars.flatMap(({ shape }, i): Shape[] =>
            shape?.kind === "polygon" || shape?.kind === "contours"
                ? [{ ...shape, label: texts[i] || "?" }]
                : [],
        );
        const area = textArea(shapes, source_width, source_height);
        const zoom = Math.min(VIEW_WIDTH / area.width, VIEW_HEIGHT / area.height, MAX_SCALE);
        const ratio = window.devicePixelRatio || 1;
        const scale = zoom * ratio;
        canvas.width = Math.round(area.width * scale);
        canvas.height = Math.round(area.height * scale);
        canvas.style.width = `${canvas.width / ratio}px`;
        const place = { x: -area.x * scale, y: -area.y * scale, scaleX: scale, scaleY: scale };
        const k = downscaleFactor(picture.header);
        ctx.drawImage(
            source,
            place.x,
            place.y,
            source.width * k * scale,
            source.height * k * scale,
        );
        drawShapes(ctx, shapes, place, ratio);
        canvas.dataset.shapes = String(shapes.length);
    }, [picture, source, chars, texts]);

    if (error !== null) return <p className="error">取图出错：{error}</p>;
    return <canvas ref={ref} className="teach-image" data-testid="teach-image" />;
}
