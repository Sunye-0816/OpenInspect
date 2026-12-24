// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 字模（教字模读文字 read.ocr_font 用，接口文档 3.28）给界面用的纯函数。

import type { FontContent, FontGlyph, FontInfo, ParamInfo } from "./api/types";
import { modelNameError } from "./models";

// 这个参数是不是选字模文件的。
export function isFontParam(op: string, param: ParamInfo): boolean {
    return op.startsWith("read.") && param.name === "font_path";
}

// 字模文件用不了的原因；能用时为 null。
export function fontProblemText(font: FontInfo): string | null {
    return font.problem === null ? null : `文件用不了（${font.problem.message}）`;
}

// 教过哪些字，写成一行；太多时只写前面的。
export function taughtText(font: FontInfo, most = 80): string {
    if (font.glyphs === 0) return "还没教过字";
    const more = font.chars.length > most ? "……" : "";
    return (
        `教过 ${font.chars.length} 种字、${font.glyphs} 个样子：` +
        font.chars.slice(0, most).join("") +
        more
    );
}

// 字模库里看、改一个文件时的一个样子。index 是它在文件里排第几，存的时候照原来的次序。
export interface GlyphEntry {
    index: number;
    glyph: FontGlyph;
}

// 按字分组，字按码位排，同一个字的几个样子照文件里的次序。
export function glyphGroups(
    glyphs: readonly FontGlyph[],
): { char: string; entries: GlyphEntry[] }[] {
    const groups = new Map<string, GlyphEntry[]>();
    glyphs.forEach((glyph, index) => {
        const group = groups.get(glyph.char);
        if (group === undefined) groups.set(glyph.char, [{ index, glyph }]);
        else group.push({ index, glyph });
    });
    return [...groups]
        .map(([char, entries]) => ({ char, entries }))
        .sort((a, b) => (a.char.codePointAt(0) ?? 0) - (b.char.codePointAt(0) ?? 0));
}

// 从文件导入：内容不是字模文件时返回原因，字对不对由服务再查。name 是默认的名字：文件里写的，没有就用文件名。
export function parseFontFile(
    fileName: string,
    text: string,
): { name: string; content: FontContent } | string {
    let content: unknown;
    try {
        content = JSON.parse(text);
    } catch {
        return `${fileName} 不是合法的 JSON 文件`;
    }
    const font = content as Partial<FontContent> | null;
    if (font?.format !== "openinspect.ocr_font" || !Array.isArray(font.glyphs)) {
        return `${fileName} 不是字模文件`;
    }
    const written = typeof font.name === "string" ? font.name : "";
    const name = modelNameError(written) === null ? written : fileName.replace(/\.json$/i, "");
    return { name, content: font as FontContent };
}
