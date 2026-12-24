// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页的图片列表，和浏览器不认的 PGM、PPM。

import { expect, test } from "@playwright/test";
import {
    applySaved,
    filterImages,
    type ImageFilter,
    sortImages,
    stepImage,
} from "../../src/annotate/imageList";
import { decodePnm, ImageSource } from "../../src/annotate/imageSource";
import type { DatasetImages, LabelObject } from "../../src/api/types";

const box = (class_id: number, ...b: [number, number, number, number]): LabelObject => ({
    class_id,
    box: b,
    polygons: [],
});

test("图片列表：按数字排，按状态翻图，存过一张以后只改几个数", () => {
    const image = (path: string, state: "labeled" | "unlabeled" | "missing", objects = 0) => ({
        path,
        state,
        objects,
    });
    const listing: DatasetImages = sortImages({
        revision: "r",
        classes: [
            { id: 1, name: "孔", objects: 5 },
            { id: 2, name: "划痕", objects: 0 },
        ],
        images: [
            image("10.png", "unlabeled"),
            image("2.png", "labeled", 3),
            image("1.png", "unlabeled"),
            image("3.png", "missing"),
        ],
    });
    const { images } = listing;
    expect(images.map((i) => i.path)).toEqual(["1.png", "2.png", "3.png", "10.png"]);
    expect(filterImages(images, "labeled").map((i) => i.path)).toEqual(["2.png"]);
    expect(stepImage(images, "all", null, 1)).toBe("1.png");
    expect(stepImage(images, "all", "2.png", 1)).toBe("10.png"); // 图不在了的跳过
    expect(stepImage(images, "unlabeled", "2.png", -1)).toBe("1.png"); // 自己不在筛选里也能翻
    expect(stepImage(images, "all", "10.png", 1)).toBeNull();

    const before = { objects: [box(1, 0, 0, 1, 1)], none: false };
    const after = { objects: [box(2, 0, 0, 1, 1), box(2, 5, 5, 1, 1)], none: false };
    const saved = applySaved(listing, "2.png", before, after);
    expect(saved.classes.map((c) => c.objects)).toEqual([4, 2]);
    expect(saved.images[1]).toEqual(image("2.png", "labeled", 2));
    const none = applySaved(
        listing,
        "1.png",
        { objects: [], none: false },
        { objects: [], none: true },
    );
    expect(none.images[0]?.state).toBe("labeled");
});

test("自动标的：确认以前不算数，确认、不要了以后改对应的数", () => {
    const listing: DatasetImages = {
        revision: "r",
        classes: [{ id: 1, name: "孔", objects: 5 }],
        images: [
            { path: "1.png", state: "unlabeled", objects: 0 },
            { path: "2.png", state: "suggested", objects: 2 },
            { path: "3.png", state: "missing", objects: 1 },
        ],
    };
    const paths = (filter: ImageFilter) => filterImages(listing.images, filter).map((i) => i.path);
    expect(paths("suggested")).toEqual(["2.png"]);
    expect(paths("unlabeled")).toEqual(["1.png", "3.png"]);
    expect(paths("labeled")).toEqual([]);

    const objects = [box(1, 0, 0, 1, 1), box(1, 5, 5, 1, 1)];
    const found = { objects, none: false, suggested: [0.9, 0.6] };
    const confirmed = applySaved(listing, "2.png", found, { objects, none: false });
    expect(confirmed.classes[0]?.objects).toBe(7);
    expect(confirmed.images[1]).toEqual({ path: "2.png", state: "labeled", objects: 2 });
    // 确认以后又撤销：回到没标。
    const undone = applySaved(confirmed, "2.png", { objects, none: false }, found);
    expect(undone.classes[0]?.objects).toBe(5);
    expect(undone.images[1]).toEqual({ path: "2.png", state: "unlabeled", objects: 0 });
});

test("PGM、PPM：8 位、16 位，有注释；坏的不认", () => {
    const bytes = (header: string, ...data: number[]) =>
        new Uint8Array([...new TextEncoder().encode(header), ...data]);
    const gray = decodePnm(bytes("P5\n# 相机\n2 1\n255\n", 0, 200));
    expect([gray.width, gray.height, ...gray.rgba]).toEqual([
        2, 1, 0, 0, 0, 255, 200, 200, 200, 255,
    ]);
    const deep = decodePnm(bytes("P5 1 1 4095 ", 0x0f, 0xff));
    expect([...deep.rgba]).toEqual([255, 255, 255, 255]);
    const color = decodePnm(bytes("P6 1 1 255\n", 10, 20, 30));
    expect([...color.rgba]).toEqual([10, 20, 30, 255]);
    for (const bad of [
        bytes("P5 2 2 255 ", 1, 2, 3),
        bytes("P2 1 1 255 1"),
        bytes("P5 1 1 0 ", 1),
    ]) {
        expect(() => decodePnm(bad)).toThrow();
    }
});

test("提前取图：只留最近几张，正看着的一直留着", async () => {
    const closed: string[] = [];
    const fetched: string[] = [];
    const source = new ImageSource("零件A", 3, async (path) => {
        fetched.push(path);
        return { close: () => closed.push(path) } as unknown as ImageBitmap;
    });
    await source.get("1.png");
    for (const path of ["2.png", "3.png", "4.png", "5.png"]) source.prepare(path);
    await expect.poll(() => closed).toEqual(["2.png", "3.png"]);
    await source.get("5.png"); // 提前取好的不用再取
    expect(fetched).toHaveLength(5);
    source.prepare("6.png");
    await expect.poll(() => closed).toEqual(["2.png", "3.png", "1.png"]);
});
