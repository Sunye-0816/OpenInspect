// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { expect, test } from "@playwright/test";
import type { DatasetInfo } from "../../src/api/types";
import { pickFolder, problemPlace, problemText, summaryText } from "../../src/datasets";
import { uploadFiles } from "../../src/datasetUpload";

const files = (...paths: string[]) => paths.map((path) => ({ path, size: 1000 }));

test("选标好的文件夹：图片和标注都传，去掉文件夹的名字，别的不传", () => {
    const folder = pickFolder(
        files(
            "零件A/result.json",
            "零件A/images/0001.JPG",
            "零件A/images/0002.png",
            "零件A/images/._0002.png",
            "零件A/README.md",
        ),
        "labeled",
    );
    expect(folder).toMatchObject({
        name: "零件A",
        images: 2,
        labels: 1,
        bytes: 3000,
        skipped: 2,
        problem: null,
    });
    expect(folder.files.map((f) => f.path)).toEqual([
        "result.json",
        "images/0001.JPG",
        "images/0002.png",
    ]);
});

test("选文件夹：少了什么、哪个文件不能传，说明原因", () => {
    const labeled = (...paths: string[]) => pickFolder(files(...paths), "labeled").problem;
    expect(labeled("a/classes.txt")).toBe("文件夹里没有图片");
    expect(labeled("a/0001.png")).toBeNull(); // 只有图片：传上来再标
    expect(labeled("a/1/2/3/4.png", "a/x.json")).toBeNull();
    expect(labeled("a/1/2/3/4/5.png", "a/x.json")).toContain("1/2/3/4/5.png 放得太深");
    expect(labeled("a/图:1.png", "a/x.json")).toContain("图:1.png 的名字不能有");
    const big = [{ path: "a/1.bmp", size: 65 * 1024 * 1024 }, ...files("a/x.json")];
    expect(pickFolder(big, "labeled").problem).toBe("1.bmp 超过 64 MB");
    const many = files("a/x.json", ...Array.from({ length: 20000 }, (_, i) => `a/${i}.png`));
    expect(pickFolder(many, "labeled").problem).toContain("最多 20000 个");
});

test("选良品图的文件夹：只传 good、defect 里的图", () => {
    const folder = pickFolder(
        files("b/good/1.png", "b/good/1.txt", "b/defect/划痕/2.png", "b/other/3.png", "b/4.png"),
        "good_defect",
    );
    expect(folder.files.map((f) => f.path)).toEqual(["good/1.png", "defect/划痕/2.png"]);
    expect(folder.problem).toBeNull();
    expect(pickFolder(files("b/1.png"), "good_defect").problem).toContain("good");
    expect(pickFolder(files("b/defect/1.png"), "good_defect").problem).toContain("good");
});

test("检查的结果怎么说", () => {
    const dataset: DatasetInfo = {
        name: "零件A",
        kind: "labeled",
        labeled_here: false,
        state: "ready",
        size_bytes: 1,
        time: "",
        summary: { images: 212, good_images: 20, skipped_images: 3, has_polygons: false },
        problem_count: 0,
    };
    expect(summaryText(dataset)).toBe(
        "共 212 张图，其中 20 张确认没有目标；另有 3 张还没标，不会用。只标了框，只能训练检测。",
    );
    expect(
        summaryText({
            ...dataset,
            kind: "good_defect",
            summary: { images: 60, good_images: 50, defect_images: 10 },
        }),
    ).toBe("良品 50 张，缺陷 10 张。");
    expect(summaryText({ ...dataset, summary: null })).toBe("");
    const problem = { code: "bad_box", file: "labels/1.txt", line: 3, message: "x" };
    expect(problemText(problem)).toBe("框或多边形的数字不对");
    expect(problemPlace(problem)).toBe("labels/1.txt 第 3 行");
    expect(problemPlace({ ...problem, line: null })).toBe("labels/1.txt");
    expect(problemPlace({ ...problem, file: null, line: null })).toBe("");
    expect(problemText({ ...problem, code: "new_code" })).toBe("x");
});

test.describe("传文件", () => {
    const original = globalThis.fetch;
    test.afterEach(() => {
        globalThis.fetch = original;
    });
    const items = Array.from({ length: 10 }, (_, i) => ({
        path: `images/${i}.png`,
        file: new Blob(["x"]),
    }));
    const pathOf = (url: unknown) =>
        new URL(String(url), "http://x").searchParams.get("path") ?? "";

    test("出错时停下来，说第一个错；接着传只传剩下的", async () => {
        const got: string[] = [];
        let broken = true;
        globalThis.fetch = (url) => {
            const path = pathOf(url);
            if (broken && path === "images/5.png") {
                const error = { code: "FailedPrecondition", reason: "disk_full", message: "" };
                return Promise.resolve(new Response(JSON.stringify({ error }), { status: 409 }));
            }
            got.push(path);
            return Promise.resolve(new Response(null, { status: 204 }));
        };
        const sent = new Set<string>();
        const signal = new AbortController().signal;
        await expect(
            uploadFiles("零件A", items, sent, () => undefined, signal),
        ).rejects.toMatchObject({ reason: "disk_full" });
        expect(sent.size).toBe(got.length);
        const before = sent.size;
        broken = false;
        let calls = 0;
        await uploadFiles("零件A", items, sent, () => calls++, signal);
        expect([...got].sort()).toEqual(items.map((i) => i.path));
        expect(calls).toBe(10 - before);
    });

    test("连接断了自己再试", async () => {
        let failures = 1;
        globalThis.fetch = () =>
            failures-- > 0
                ? Promise.reject(new TypeError("network"))
                : Promise.resolve(new Response(null, { status: 204 }));
        const sent = new Set<string>();
        const signal = new AbortController().signal;
        await uploadFiles("零件A", items.slice(0, 2), sent, () => undefined, signal);
        expect(sent.size).toBe(2);
    });
});
