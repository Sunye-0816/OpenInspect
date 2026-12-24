// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 字模：哪个参数选字模文件，教过哪些字怎么写，字模库里怎么分组，导入的文件怎么认。

import { expect, test } from "@playwright/test";
import type { FontGlyph, FontInfo, ParamInfo } from "../../src/api/types";
import {
    fontProblemText,
    glyphGroups,
    isFontParam,
    parseFontFile,
    taughtText,
} from "../../src/fonts";

function font(more: Partial<FontInfo>): FontInfo {
    return {
        name: "喷码",
        path: "D:/OI/fonts/喷码.json",
        revision: "1",
        glyphs: 0,
        chars: [],
        problem: null,
        size_bytes: 1,
        time: "2026-12-25T10:30:00.000+08:00",
        used_by: [],
        ...more,
    };
}

test("哪个参数选字模文件", () => {
    const param = (name: string) => ({ name }) as ParamInfo;
    expect(isFontParam("read.ocr_font", param("font_path"))).toBe(true);
    expect(isFontParam("read.ocr_font_fixtured", param("font_path"))).toBe(true);
    expect(isFontParam("read.ocr_font", param("charset"))).toBe(false);
    expect(isFontParam("draw.label", param("font_path"))).toBe(false);
});

test("教过哪些字、文件用不了", () => {
    expect(taughtText(font({}))).toBe("还没教过字");
    expect(taughtText(font({ glyphs: 5, chars: ["0", "A", "号"] }))).toBe(
        "教过 3 种字、5 个样子：0A号",
    );
    expect(taughtText(font({ glyphs: 9, chars: [..."0123456"] }), 3)).toBe(
        "教过 7 种字、9 个样子：012……",
    );
    expect(fontProblemText(font({}))).toBeNull();
    expect(fontProblemText(font({ problem: { code: "InvalidArgument", message: "bad" } }))).toBe(
        "文件用不了（bad）",
    );
});

test("字模库里按字分组，记着在文件里排第几", () => {
    const glyph = (char: string, aspect: number): FontGlyph => ({
        char,
        pixels: [],
        aspect,
        top: 0,
        bottom: 1,
    });
    const groups = glyphGroups([glyph("B", 1), glyph("0", 2), glyph("B", 3)]);
    expect(groups.map((g) => g.char)).toEqual(["0", "B"]);
    expect(groups[1]?.entries.map((e) => [e.index, e.glyph.aspect])).toEqual([
        [0, 1],
        [2, 3],
    ]);
});

test("导入的文件：认出字模文件，名字先用里面写的", () => {
    const font = { format: "openinspect.ocr_font", version: 1, name: "喷码", glyphs: [] };
    expect(parseFontFile("下载 (1).json", JSON.stringify(font))).toEqual({
        name: "喷码",
        content: font,
    });
    const unnamed = JSON.stringify({ ...font, name: "" });
    expect(parseFontFile("激光.JSON", unnamed)).toMatchObject({ name: "激光" });
    expect(parseFontFile("a.json", "{")).toBe("a.json 不是合法的 JSON 文件");
    expect(parseFontFile("model.json", '{"name":"x"}')).toBe("model.json 不是字模文件");
    expect(parseFontFile("a.json", "null")).toBe("a.json 不是字模文件");
});
