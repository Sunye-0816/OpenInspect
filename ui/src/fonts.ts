// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 字模（教字模读文字 read.ocr_font 用，接口文档 3.28）给界面用的纯函数。

import type { FontInfo, ParamInfo } from "./api/types";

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
