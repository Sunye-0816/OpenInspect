// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 教字模（ARCHITECTURE.md 的“教字模读文字”）的纯函数：试跑用的流程、把试跑的输出对成一个个字、写的内容和图上
// 分出来的对不对得上、默认存哪几个。

import type { FontContent, FontGlyph, TryResult } from "../api/types";
import type { OutputValue } from "../live/messages";
import { overlayShapes, type Shape } from "../live/overlay";

type Json = Record<string, unknown>;

// 每个字默认最多留几个样子：再多认得也不会更准，只会更慢。
export const USUAL_SAMPLES = 5;

function isRecord(v: unknown): v is Json {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

// 写的内容：一行对一行，空白不算（全角空格也不算），空行不算。
export function teachLines(text: string): string[] {
    return text
        .split("\n")
        .map((line) => line.replace(/\s/g, ""))
        .filter((line) => line !== "");
}

// 教字用的试跑：只跑这个节点和它前面的节点，让它按写的内容分字、给出字模。fontPath 是要存进去的字模文件，
// 新建时为空字符串。“只认这些字”不带：要教的字可能不在里面。
export function teachContent(
    content: Readonly<Json>,
    nodeId: string,
    fontPath: string,
    expected: readonly string[],
): Json {
    const nodes = Array.isArray(content.nodes) ? content.nodes.filter(isRecord) : [];
    const needed = new Set<unknown>([nodeId]);
    // Set 边走边加，后面加进来的也会走到。
    for (const id of needed) {
        const inputs = nodes.find((n) => n.id === id)?.inputs;
        if (!isRecord(inputs)) continue;
        for (const from of Object.values(inputs)) {
            if (typeof from === "string") needed.add(from.split(".")[0]);
        }
    }
    return {
        format: content.format,
        version: content.version,
        inputs: content.inputs ?? [],
        nodes: nodes
            .filter((n) => needed.has(n.id))
            .map(({ ui: _ui, ...n }) => {
                if (n.id !== nodeId) return n;
                const { charset: _charset, ...params } = isRecord(n.params) ? n.params : {};
                return {
                    ...n,
                    params: {
                        ...params,
                        font_path: fontPath,
                        teach: true,
                        teach_text: expected.join("\n"),
                    },
                };
            }),
    };
}

// 图上分出来的一个字。
export interface FoundChar {
    glyph: FontGlyph;
    // 这个字是什么；没认出来、没对上时为空字符串。
    text: string;
    // 画在图上的框，没有时为 null。
    shape: Shape | null;
}

function isGlyph(v: unknown): v is FontGlyph {
    return (
        isRecord(v) &&
        typeof v.char === "string" &&
        Array.isArray(v.pixels) &&
        v.pixels.every((row) => typeof row === "string") &&
        typeof v.aspect === "number" &&
        typeof v.top === "number" &&
        typeof v.bottom === "number"
    );
}

function listOf(out: OutputValue | undefined): unknown[] {
    return Array.isArray(out?.value) ? out.value : [];
}

// 试跑的结果里这个节点分出来的字，一行一组。输出不对时为 null。
export function foundLines(
    result: TryResult,
    nodeId: string,
    expected: readonly string[],
): FoundChar[][] | null {
    const outputs = result.nodes.find((n) => n.id === nodeId)?.outputs;
    const json = outputs?.glyphs?.value;
    if (outputs === undefined || typeof json !== "string") return null;
    let glyphs: unknown;
    try {
        glyphs = JSON.parse(json);
    } catch {
        return null;
    }
    const chars = listOf(outputs.chars);
    if (!Array.isArray(glyphs) || !glyphs.every(isGlyph) || glyphs.length !== chars.length) {
        return null;
    }
    const lines: FoundChar[][] = [];
    let at = 0;
    for (const line of listOf(outputs.detections)) {
        const text = isRecord(line) && typeof line.text === "string" ? line.text : "";
        const count = [...text.replaceAll(" ", "")].length;
        const own = glyphs.slice(at, at + count);
        // 对上了的行，写的就是它的内容（写的里面可以有问号）；没对上时问号是没认出来。
        const labelled = own.map((g) => g.char).join("") === expected[lines.length];
        lines.push(
            own.map((glyph, i): FoundChar => {
                const [shape] = overlayShapes({
                    char: { type: "Detection", value: chars[at + i] },
                });
                return {
                    glyph,
                    text: labelled || glyph.char !== "?" ? glyph.char : "",
                    shape: shape ?? null,
                };
            }),
        );
        at += count;
    }
    return lines;
}

// 写的内容和图上分出来的对不对得上：ok 为 false 时 text 说明差在哪。
export function matchNote(
    expected: readonly string[],
    lines: readonly (readonly FoundChar[])[],
): { ok: boolean; text: string } {
    const total = lines.reduce((n, line) => n + line.length, 0);
    if (total === 0) {
        return {
            ok: false,
            text: "图上没找到字。看看读字的区域、字的明暗、字高这几个参数对不对。",
        };
    }
    const found = `图上分出 ${lines.length} 行、${total} 个字`;
    if (expected.length === 0) {
        return { ok: false, text: `${found}。在上面写上图上的内容，每个字是什么就填好了。` };
    }
    if (expected.length !== lines.length) {
        return { ok: false, text: `写了 ${expected.length} 行，图上只分出 ${lines.length} 行。` };
    }
    for (const [i, line] of lines.entries()) {
        const text = expected[i] ?? "";
        const written = [...text].length;
        if (written !== line.length) {
            return {
                ok: false,
                text: `第 ${i + 1} 行写了 ${written} 个字，图上分出 ${line.length} 个，对不上。`,
            };
        }
    }
    return { ok: true, text: `${found}，都对上了。` };
}

// 每种字已经有几个样子。
export function sampleCounts(glyphs: readonly FontGlyph[]): Map<string, number> {
    const counts = new Map<string, number>();
    for (const g of glyphs) counts.set(g.char, (counts.get(g.char) ?? 0) + 1);
    return counts;
}

// 默认存哪几个：知道是什么字的，每种字连已经有的一共不超过 USUAL_SAMPLES 个。
export function usualPicks(
    texts: readonly string[],
    existing: ReadonlyMap<string, number>,
): boolean[] {
    const counts = new Map(existing);
    return texts.map((text) => {
        const n = counts.get(text) ?? 0;
        if (text === "" || n >= USUAL_SAMPLES) return false;
        counts.set(text, n + 1);
        return true;
    });
}

export function newFont(name: string, glyphs: FontGlyph[]): FontContent {
    return { format: "openinspect.ocr_font", version: 1, name, glyphs };
}
