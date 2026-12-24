// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 字模：哪个参数选字模文件，教过哪些字怎么写。

import { expect, test } from "@playwright/test";
import type { FontInfo, ParamInfo } from "../../src/api/types";
import { fontProblemText, isFontParam, taughtText } from "../../src/fonts";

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
