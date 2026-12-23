// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练曲线：横轴是第几轮（缺陷检测是第几步），一条线一张图，自己用 SVG 画。最好的一轮标出来；鼠标移上去看
// 每一轮的数。

import { type PointerEvent, useState } from "react";
import { formatNumber } from "../text";
import type { CurvePoint } from "../training";

const WIDTH = 420;
const HEIGHT = 130;
const LEFT = 36;
const RIGHT = 12;
const TOP = 10;
const BOTTOM = 20;

interface Props {
    title: string;
    points: readonly CurvePoint[];
    unit: "轮" | "步";
    // 横轴画到第几轮（总轮数）。
    lastX: number;
    // 纵轴的最大值；不给时按数据取整。
    max?: number;
    // 标出最大的一轮。
    markBest?: boolean;
}

// 不小于 v 的整数刻度：1、2、2.5、5 乘以 10 的幂。
function niceMax(v: number): number {
    if (!(v > 0)) return 1;
    const power = 10 ** Math.floor(Math.log10(v));
    return ([1, 2, 2.5, 5, 10].find((m) => m * power >= v) ?? 10) * power;
}

const short = (v: number) => formatNumber(Number(v.toPrecision(3)));

export function TrainingCurve({ title, points, unit, lastX, max, markBest = false }: Props) {
    const [hover, setHover] = useState<number | null>(null);
    const last = points.at(-1);
    if (last === undefined) return null;
    const top = max ?? niceMax(Math.max(...points.map((p) => p.y)));
    const firstX = points[0]?.x ?? 0;
    const span = Math.max(1, Math.max(lastX, last.x) - firstX);
    const x = (v: number) => LEFT + ((v - firstX) / span) * (WIDTH - LEFT - RIGHT);
    const y = (v: number) => HEIGHT - BOTTOM - (Math.min(v, top) / top) * (HEIGHT - TOP - BOTTOM);
    const best = markBest ? points.reduce((a, b) => (b.y > a.y ? b : a)) : null;
    const pointed = hover === null ? undefined : points[hover];

    function move(e: PointerEvent<SVGSVGElement>) {
        const box = e.currentTarget.getBoundingClientRect();
        const at = ((e.clientX - box.left) / box.width) * WIDTH;
        let nearest = 0;
        points.forEach((p, i) => {
            const old = points[nearest];
            if (old !== undefined && Math.abs(x(p.x) - at) < Math.abs(x(old.x) - at)) nearest = i;
        });
        setHover(nearest);
    }

    const shown = pointed ?? last;
    const bestText = best === null ? "" : `，最好 ${short(best.y)}（第 ${best.x} ${unit}）`;
    return (
        <figure className="training-curve">
            <figcaption>
                {title}
                <span>
                    第 {shown.x} {unit} {short(shown.y)}
                    {bestText}
                </span>
            </figcaption>
            <svg
                viewBox={`0 0 ${WIDTH} ${HEIGHT}`}
                role="img"
                aria-label={`${title}：第 ${last.x} ${unit} ${short(last.y)}${bestText}`}
                onPointerMove={move}
                onPointerLeave={() => setHover(null)}
            >
                {[0, top / 2, top].map((v) => (
                    <g key={v}>
                        <line className="grid" x1={LEFT} x2={WIDTH - RIGHT} y1={y(v)} y2={y(v)} />
                        <text x={LEFT - 6} y={y(v) + 4} textAnchor="end">
                            {short(v)}
                        </text>
                    </g>
                ))}
                <text x={LEFT} y={HEIGHT - 4}>
                    {firstX}
                </text>
                <text x={WIDTH - RIGHT} y={HEIGHT - 4} textAnchor="end">
                    {firstX + span} {unit}
                </text>
                {pointed !== undefined && (
                    <line
                        className="cross"
                        x1={x(pointed.x)}
                        x2={x(pointed.x)}
                        y1={TOP}
                        y2={HEIGHT - BOTTOM}
                    />
                )}
                <polyline points={points.map((p) => `${x(p.x)},${y(p.y)}`).join(" ")} />
                {[best, pointed ?? last].map(
                    (p, i) => p !== null && <circle key={i} cx={x(p.x)} cy={y(p.y)} r={4} />,
                )}
            </svg>
        </figure>
    );
}
