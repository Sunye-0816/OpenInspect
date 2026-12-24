// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页的测试共用的：带一个训练目录的真服务，在图上点、拖，看存在服务那边的是什么。

import { readFileSync } from "node:fs";
import path from "node:path";
import { expect, type Page } from "@playwright/test";
import { partImage } from "./images";
import { TestStation } from "./station";

export const WIDTH = 800;
export const HEIGHT = 600;
export const PART = partImage(WIDTH, HEIGHT);

interface Coco {
    images: { id: number; file_name: string; width: number; height: number }[];
    annotations: {
        image_id: number;
        category_id: number;
        bbox: number[];
        segmentation: number[][];
    }[];
    categories: { id: number; name: string }[];
}

export class AnnotateStation {
    readonly station: TestStation;
    readonly token: string;

    private constructor(station: TestStation, token: string) {
        this.station = station;
        this.token = token;
    }

    static async start(): Promise<AnnotateStation> {
        const station = await TestStation.start();
        await station.installTraining();
        return new AnnotateStation(station, await station.login());
    }

    saved(name = "零件A"): Coco {
        const files = path.join(this.station.trainingDir, "datasets", name, "files");
        return JSON.parse(readFileSync(path.join(files, "annotations.json"), "utf8")) as Coco;
    }

    // 一张图存成了什么，例如 ["孔 框", "划痕 轮廓"]；没标时为 null。
    objectsOf(file: string): string[] | null {
        const coco = this.saved();
        const image = coco.images.find((i) => i.file_name === file);
        if (image === undefined) return null;
        return coco.annotations
            .filter((a) => a.image_id === image.id)
            .map((a) => {
                const name = coco.categories.find((c) => c.id === a.category_id)?.name;
                return `${name} ${a.segmentation.length > 0 ? "轮廓" : "框"}`;
            });
    }

    private async call(method: string, url: string, type: string, body: string | Uint8Array) {
        const res = await fetch(`${this.station.url()}api/v1/training/datasets${url}`, {
            method,
            headers: { Authorization: `Bearer ${this.token}`, "Content-Type": type },
            body: typeof body === "string" ? body : new Uint8Array(body),
        });
        expect(res.ok).toBe(true);
    }

    // 另一个人把一张图的标注换成 objects。
    async putLabels(
        file: string,
        objects: { class_id: number; box: [number, number, number, number] }[],
    ) {
        const url = `${this.station.url()}api/v1/training/datasets/${encodeURIComponent("零件A")}/labels?path=${file}`;
        const headers = { Authorization: `Bearer ${this.token}` };
        const read = await fetch(url, { headers });
        const { revision } = (await read.json()) as { revision: string };
        const res = await fetch(url, {
            method: "PUT",
            headers: {
                ...headers,
                "Content-Type": "application/json",
                "If-Match": `"${revision}"`,
            },
            body: JSON.stringify({ width: WIDTH, height: HEIGHT, objects }),
        });
        expect(res.status).toBe(200);
    }

    async createDataset(files: Record<string, Buffer | string>, name = "零件A") {
        await this.call("POST", "", "application/json", JSON.stringify({ name, kind: "labeled" }));
        for (const [file, body] of Object.entries(files)) {
            const url = `/${encodeURIComponent(name)}/files?path=${encodeURIComponent(file)}`;
            await this.call("PUT", url, "application/octet-stream", body);
        }
    }

    async openDatasets(page: Page) {
        await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), this.token);
        await page.goto(this.station.url());
        await page.getByRole("button", { name: "模型", exact: true }).click();
        await page.getByRole("tab", { name: "数据集" }).click();
    }

    async openAnnotate(page: Page, name = "零件A") {
        await this.openDatasets(page);
        await page.getByTestId("datasets").getByRole("button", { name }).click();
        await page.getByTestId("dataset-detail").getByRole("button", { name: "标注" }).click();
        await expect(page.getByTestId("annotate-image")).toHaveAttribute(
            "data-image",
            `${WIDTH}x${HEIGHT}`,
        );
    }
}

// 原图上的一点在页面上的位置。
export async function at(page: Page, x: number, y: number): Promise<[number, number]> {
    const canvas = page.getByTestId("annotate-image");
    const box = (await canvas.boundingBox())!;
    const [zoom, cx, cy] = await canvas.evaluate((c) =>
        [c.dataset.zoom, c.dataset.cx, c.dataset.cy].map(Number),
    );
    return [box.x + box.width / 2 + (x - cx!) * zoom!, box.y + box.height / 2 + (y - cy!) * zoom!];
}

export async function click(page: Page, x: number, y: number) {
    await page.mouse.click(...(await at(page, x, y)));
}

export async function drag(page: Page, from: [number, number], to: [number, number]) {
    await page.mouse.move(...(await at(page, ...from)));
    await page.mouse.down();
    await page.mouse.move(...(await at(page, (from[0] + to[0]) / 2, (from[1] + to[1]) / 2)));
    await page.mouse.move(...(await at(page, ...to)));
    await page.mouse.up();
}

export async function addClass(page: Page, name: string) {
    await page.getByLabel("新类别的名字").fill(name);
    await page.getByRole("button", { name: "加上" }).click();
    await expect(page.getByRole("button", { name: `给“${name}”改名` })).toBeVisible();
}

export const status = (page: Page) => page.getByTestId("annotate-saved");
export const objects = (page: Page) =>
    page.getByRole("region", { name: "这张图里的目标" }).locator(".annotate-class");
