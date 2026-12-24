// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页左边的图片列表：排序、筛选、翻图，存过一张以后改哪几个数。

import type { DatasetImages, LabelImageState } from "../api/types";
import type { Marks } from "./labelSaver";

export type ImageFilter = "all" | "unlabeled" | "labeled" | "suggested";

export const IMAGE_STATE_TEXT: Record<LabelImageState, string> = {
    labeled: "已标",
    unlabeled: "没标",
    suggested: "待确认",
    missing: "图不在了",
};

const byName = new Intl.Collator("zh-CN", { numeric: true });

// 按名字排，里面的数字按大小（2.png 在 10.png 前面）。
export function sortImages(listing: DatasetImages): DatasetImages {
    const images = [...listing.images].sort((a, b) => byName.compare(a.path, b.path));
    return { ...listing, images };
}

export function filterImages(
    images: DatasetImages["images"],
    filter: ImageFilter,
): DatasetImages["images"] {
    if (filter === "all") return images;
    // 图不在了的也要重新标，算没标的。
    return images.filter((i) => (i.state === "missing" ? "unlabeled" : i.state) === filter);
}

// 从 path 往前（-1）、往后（1）数，下一张图在哪；到头了为 null。path 自己可能已经筛掉了，所以在全部图里数。
export function stepImage(
    images: DatasetImages["images"],
    filter: ImageFilter,
    path: string | null,
    step: 1 | -1,
): string | null {
    const from = images.findIndex((i) => i.path === path);
    for (let at = from + step; at >= 0 && at < images.length; at += step) {
        const image = images[at]!;
        if (image.state !== "missing" && filterImages([image], filter).length > 0)
            return image.path;
    }
    return null;
}

export function marksState(marks: Marks): LabelImageState {
    if (marks.suggested !== undefined) return "unlabeled";
    return marks.objects.length > 0 || marks.none ? "labeled" : "unlabeled";
}

// 一张图存成 after 以后的列表，before 是上次存的：不用为一张图把几万张重读一遍。
export function applySaved(
    listing: DatasetImages,
    path: string,
    before: Marks,
    after: Marks,
): DatasetImages {
    // 没确认的不算数。
    const counted = (marks: Marks) => (marks.suggested === undefined ? marks.objects : []);
    const count = (marks: Marks, id: number) =>
        counted(marks).filter((o) => o.class_id === id).length;
    return {
        ...listing,
        classes: listing.classes.map((c) => ({
            ...c,
            objects: c.objects + count(after, c.id) - count(before, c.id),
        })),
        images: listing.images.map((i) =>
            i.path === path
                ? { path, state: marksState(after), objects: counted(after).length }
                : i,
        ),
    };
}
