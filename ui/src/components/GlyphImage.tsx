// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一个字模的小图：20×28，白底黑字，显示多大由样式定。

import { useEffect, useRef } from "react";
import type { FontGlyph } from "../api/types";

export function GlyphImage({ glyph }: { glyph: FontGlyph }) {
    const ref = useRef<HTMLCanvasElement>(null);
    const width = glyph.pixels[0]?.length ?? 0;
    const height = glyph.pixels.length;
    useEffect(() => {
        const ctx = ref.current?.getContext("2d");
        if (ctx == null || width === 0) return;
        const image = new ImageData(width, height);
        glyph.pixels.forEach((row, y) => {
            for (let x = 0; x < width; x++) {
                const light = 255 - 17 * (parseInt(row[x] ?? "0", 16) || 0);
                image.data.set([light, light, light, 255], 4 * (y * width + x));
            }
        });
        ctx.putImageData(image, 0, 0);
    }, [glyph, width, height]);
    return <canvas ref={ref} width={width} height={height} className="glyph-image" aria-hidden />;
}
