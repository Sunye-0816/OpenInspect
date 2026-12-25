// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程的输入跟着工位的相机改。

import { expect, test } from "@playwright/test";
import { parseFlow } from "../../src/flow/flowFile";
import { buildGraph } from "../../src/flow/graph";
import { nodeSize } from "../../src/flow/layout";
import {
    applyInputChanges,
    changesText,
    inputChanges,
    newInputPositions,
} from "../../src/flow/matchCameras";

function flow(inputs: string[], links: Record<string, string>[] = []) {
    return {
        format: "openinspect.flow",
        version: 1,
        inputs: inputs.map((name) => ({ name, type: "Image" })),
        nodes: links.map((l, i) => ({ id: `n${i}`, op: "x.y", inputs: l, params: { a: 1 } })),
        outputs: ["n0.out"],
        ui: { inputs: { image: { x: 10, y: 20 }, side: { x: 10, y: 200 } }, zoom: 2 },
    };
}

function change(content: Record<string, unknown>, cameras: string[]) {
    const changes = inputChanges(content, cameras);
    if (changes === null) return null;
    return { changes, next: applyInputChanges(content, cameras, changes) };
}

test("已经一样、次序不同、没有相机、文件认不出来时不用改", () => {
    expect(inputChanges(flow(["a", "b"]), ["b", "a"])).toBeNull();
    expect(inputChanges(flow(["image"]), [])).toBeNull();
    expect(inputChanges({ nodes: 1 }, ["image"])).toBeNull();
});

test("一台配成两台：原来的输入接到主相机上，位置留着，原来的内容不动", () => {
    const before = flow(["image"], [{ image: "input.image" }, { a: "input.image", b: "n0.out" }]);
    const copy = structuredClone(before);
    const { changes, next } = change(before, ["top", "side"])!;
    expect(changes).toEqual({ renamed: [["image", "top"]], added: ["side"], removed: [] });
    expect(changesText(changes)).toBe("image 改成 top，接好的线跟着走；加上 side");
    expect(next).toMatchObject({
        inputs: [
            { name: "top", type: "Image" },
            { name: "side", type: "Image" },
        ],
        nodes: [
            { id: "n0", inputs: { image: "input.top" }, params: { a: 1 } },
            { id: "n1", inputs: { a: "input.top", b: "n0.out" } },
        ],
        outputs: ["n0.out"],
        ui: { inputs: { top: { x: 10, y: 20 } }, zoom: 2 },
    });
    expect(before).toEqual(copy);
    // 主相机还叫 image 时不改名，只加。
    expect(inputChanges(before, ["image", "side"])).toEqual({
        renamed: [],
        added: ["side"],
        removed: [],
    });
});

test("相机改名：只改那一台的线；删相机：线一起去掉", () => {
    const before = flow(["image", "side"], [{ a: "input.image", b: "input.side" }]);
    const renamed = change(before, ["image", "left"])!;
    expect(renamed.changes.renamed).toEqual([["side", "left"]]);
    expect(renamed.next).toMatchObject({
        nodes: [{ inputs: { a: "input.image", b: "input.left" } }],
        ui: { inputs: { image: { x: 10, y: 20 }, left: { x: 10, y: 200 } } },
    });
    const removed = change(before, ["image"])!;
    expect(changesText(removed.changes)).toBe("去掉 side 和从它接出去的线");
    expect(removed.next.nodes).toEqual([
        { id: "n0", op: "x.y", inputs: { a: "input.image" }, params: { a: 1 } },
    ]);
    expect(removed.next.ui).toEqual({ inputs: { image: { x: 10, y: 20 } }, zoom: 2 });
    expect(removed.next.inputs).toEqual([{ name: "image", type: "Image" }]);
});

test("记着在相机窗口里改过哪些名字时照着来，不靠次序猜", () => {
    const content = flow(["a", "b"], [{ x: "input.a", y: "input.b" }]);
    // 改了两次名，又换成主相机。
    expect(
        inputChanges(
            content,
            ["d", "b2"],
            [
                ["b", "b1"],
                ["a", "d"],
                ["b1", "b2"],
            ],
        ),
    ).toEqual({
        renamed: [
            ["a", "d"],
            ["b", "b2"],
        ],
        added: [],
        removed: [],
    });
    // a 改成 c，b 又改成 a：名字还在的也要改，两条线不串。
    const log: [string, string][] = [
        ["a", "c"],
        ["b", "a"],
    ];
    const swapped = inputChanges(content, ["c", "a"], log)!;
    expect(applyInputChanges(content, ["c", "a"], swapped).nodes).toMatchObject([
        { inputs: { x: "input.c", y: "input.a" } },
    ]);
    // 删掉一台再加一台：新的不接到删掉那台的线上。
    expect(inputChanges(content, ["a", "back"], [["b", null]])).toEqual({
        renamed: [],
        added: ["back"],
        removed: ["b"],
    });
    // 只有一个输入时总是接到主相机上。
    expect(inputChanges(flow(["a"]), ["side"], [["a", null]])).toEqual({
        renamed: [["a", "side"]],
        added: [],
        removed: [],
    });
});

test("新加的输入从最下面那个往下排，不叠在一起", () => {
    const { changes, next } = change(flow(["image"]), ["image", "a", "b"])!;
    const parsed = parseFlow(next);
    if (!parsed.ok) throw new Error(parsed.error);
    const graph = buildGraph(parsed.flow, new Map());
    const at = newInputPositions(graph, changes.added);
    const height = nodeSize(graph.nodes[0]!).height;
    expect([...at.keys()]).toEqual(["input.a", "input.b"]);
    expect(at.get("input.a")).toEqual({ x: 10, y: 20 + height + 32 });
    expect(at.get("input.b")).toEqual({ x: 10, y: 20 + 2 * (height + 32) });
});
