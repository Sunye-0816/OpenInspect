// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 教字模的纯函数：试跑用的流程只留要用的节点，试跑的输出对成一个个字，写的内容对不上时说明差在哪，默认存哪几个。

import { expect, test } from "@playwright/test";
import type { TryResult } from "../../src/api/types";
import {
    foundLines,
    matchNote,
    sampleCounts,
    teachContent,
    teachLines,
    usualPicks,
} from "../../src/flow/teach";
import { glyph } from "../e2e/fontFlow";

test("写的内容：空格、全角空格、空行都不算", () => {
    expect(teachLines("LOT 26\r\n\n 号\u3000码 \n")).toEqual(["LOT26", "号码"]);
    expect(teachLines("  \n")).toEqual([]);
});

test("试跑只留要教的节点和它前面的，不改别的参数", () => {
    const content = {
        format: "openinspect.flow",
        version: 1,
        name: "一号",
        inputs: [{ name: "image", type: "Image" }],
        nodes: [
            {
                id: "find",
                op: "locate.shape_match",
                inputs: { image: "input.image" },
                ui: { x: 1 },
            },
            {
                id: "read",
                op: "read.ocr_font_fixtured",
                inputs: { image: "input.image", poses: "find.poses" },
                params: { width: 300, charset: "0-9", font_path: "../fonts/旧.json" },
                ui: { x: 2 },
            },
            { id: "judge", op: "judge.text", inputs: { detections: "read.detections" } },
        ],
        outputs: ["judge.pass"],
        part_id_from: "judge.text",
    };
    expect(teachContent(content, "read", "D:/fonts/a.json", ["AB", "1"])).toEqual({
        format: "openinspect.flow",
        version: 1,
        inputs: content.inputs,
        nodes: [
            { id: "find", op: "locate.shape_match", inputs: { image: "input.image" } },
            {
                id: "read",
                op: "read.ocr_font_fixtured",
                inputs: { image: "input.image", poses: "find.poses" },
                params: {
                    width: 300,
                    font_path: "D:/fonts/a.json",
                    teach: true,
                    teach_text: "AB\n1",
                },
            },
        ],
    });
});

// 试跑的结果：每行的内容，字模、框按次序给。
function result(
    lines: string[],
    glyphs = JSON.stringify([...lines.join("")].map((c) => glyph(c))),
) {
    const box = { kind: "rotated_rect", cx: 5, cy: 5, width: 4, height: 6, angle_deg: 0 };
    const detections = (texts: string[], name: string) => ({
        type: "std::vector<Detection>",
        value: texts.map((text) => ({ class_id: 0, class_name: name, confidence: 1, box, text })),
    });
    return {
        nodes: [
            {
                id: "read",
                outputs: {
                    // 整行的内容里有按字距猜的空格。
                    detections: detections(
                        lines.map((l) => [...l].join(" ")),
                        "text",
                    ),
                    chars: detections([...lines.join("")], "char"),
                    glyphs: { type: "std::string", value: glyphs },
                },
            },
        ],
    } as unknown as TryResult;
}

test("试跑的输出对成一行行的字，没认出来的留空", () => {
    const lines = foundLines(result(["A?", "?1"]), "read", ["AB", "?1"]);
    // 第一行没对上，问号是没认出来；第二行写的就是问号。
    expect(lines?.map((line) => line.map((c) => c.text))).toEqual([
        ["A", ""],
        ["?", "1"],
    ]);
    expect(lines?.[0]?.[0]?.shape?.kind).toBe("polygon");
    expect(foundLines(result([]), "read", [])).toEqual([]);

    expect(foundLines(result(["A"]), "别的", [])).toBeNull();
    expect(foundLines(result(["A"], "{"), "read", [])).toBeNull();
    expect(foundLines(result(["A"], "[]"), "read", [])).toBeNull();
    expect(foundLines(result(["A"], '[{"char":"A"}]'), "read", [])).toBeNull();
});

test("对不上时说明差在哪", () => {
    const lines = foundLines(result(["LOT", "26"]), "read", []) ?? [];
    expect(matchNote(["LOT", "26"], lines)).toEqual({
        ok: true,
        text: "图上分出 2 行、5 个字，都对上了。",
    });
    expect(matchNote([], lines).text).toContain("图上分出 2 行、5 个字。在上面写上图上的内容");
    expect(matchNote(["LOT"], lines).text).toBe("写了 1 行，图上只分出 2 行。");
    expect(matchNote(["LOT", "2612"], lines)).toEqual({
        ok: false,
        text: "第 2 行写了 4 个字，图上分出 2 个，对不上。",
    });
    expect(matchNote(["LOT"], []).text).toContain("图上没找到字");
});

test("默认每种字连已经有的最多存 5 个样子，不知道是什么的不存", () => {
    const existing = sampleCounts([glyph("0"), glyph("0"), glyph("0"), glyph("0"), glyph("A")]);
    expect(usualPicks(["0", "0", "A", "", "B"], existing)).toEqual([
        true,
        false,
        true,
        false,
        true,
    ]);
});
