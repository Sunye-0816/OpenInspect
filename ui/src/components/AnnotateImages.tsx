// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页左边的图片列表。可能有两万张，只画看得到的那几行。

import { useLayoutEffect, useRef, useState } from "react";
import type { DatasetImages } from "../api/types";
import { filterImages, IMAGE_STATE_TEXT, type ImageFilter } from "../annotate/imageList";

const ROW = 40;
const FILTERS: { id: ImageFilter; text: string }[] = [
    { id: "all", text: "全部" },
    { id: "unlabeled", text: "没标" },
    { id: "labeled", text: "已标" },
    { id: "suggested", text: "待确认" },
];

interface Props {
    images: DatasetImages["images"];
    filter: ImageFilter;
    current: string | null;
    onFilter(filter: ImageFilter): void;
    onOpen(path: string): void;
}

export function AnnotateImages({ images, filter, current, onFilter, onOpen }: Props) {
    const list = useRef<HTMLDivElement>(null);
    const [scroll, setScroll] = useState({ top: 0, height: 0 });
    const shown = filterImages(images, filter);
    const labeled = filterImages(images, "labeled").length;
    const suggested = filterImages(images, "suggested").length;
    // “待确认”只在有的时候才有；正选着它时留着。
    const filters = FILTERS.filter(
        (f) => f.id !== "suggested" || suggested > 0 || filter === "suggested",
    );
    const at = shown.findIndex((i) => i.path === current);

    useLayoutEffect(() => {
        const box = list.current;
        if (box === null) return;
        const update = () => setScroll({ top: box.scrollTop, height: box.clientHeight });
        update();
        const observer = new ResizeObserver(update);
        observer.observe(box);
        return () => observer.disconnect();
    }, []);

    // 正在标的那张保持看得见。
    useLayoutEffect(() => {
        const box = list.current;
        if (box === null || at < 0) return;
        if (at * ROW < box.scrollTop) box.scrollTop = at * ROW;
        const bottom = (at + 1) * ROW - box.clientHeight;
        if (bottom > box.scrollTop) box.scrollTop = bottom;
    }, [at]);

    const first = Math.max(0, Math.floor(scroll.top / ROW) - 5);
    const rows = shown.slice(first, Math.ceil((scroll.top + scroll.height) / ROW) + 5);
    return (
        <aside className="annotate-images" aria-label="图片">
            <p data-testid="annotate-progress">
                已标 {labeled} / {images.length} 张{suggested > 0 && `，待确认 ${suggested} 张`}
            </p>
            <div className="annotate-filter" role="group" aria-label="看哪些图">
                {filters.map((f) => (
                    <button
                        key={f.id}
                        type="button"
                        aria-pressed={f.id === filter}
                        onClick={() => onFilter(f.id)}
                    >
                        {f.text}
                    </button>
                ))}
            </div>
            <div
                ref={list}
                className="annotate-list"
                onScroll={(e) => {
                    const box = e.currentTarget;
                    setScroll({ top: box.scrollTop, height: box.clientHeight });
                }}
            >
                <ul style={{ height: shown.length * ROW }}>
                    {rows.map((image, i) => (
                        <li key={image.path} style={{ top: (first + i) * ROW, height: ROW }}>
                            <button
                                type="button"
                                aria-current={image.path === current}
                                disabled={image.state === "missing"}
                                title={image.path}
                                onClick={() => onOpen(image.path)}
                            >
                                <span className="annotate-path">{image.path}</span>
                                <span className={`annotate-state ${image.state}`}>
                                    {image.state !== "labeled"
                                        ? IMAGE_STATE_TEXT[image.state]
                                        : image.objects === 0
                                          ? "没有目标"
                                          : `${image.objects} 个`}
                                </span>
                            </button>
                        </li>
                    ))}
                </ul>
                {shown.length === 0 && (
                    <p className="placeholder">
                        {images.length === 0 ? "这个数据集里还没有图片。" : "没有这样的图。"}
                    </p>
                )}
            </div>
        </aside>
    );
}
