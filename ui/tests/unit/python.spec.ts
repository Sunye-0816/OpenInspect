// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Python 算子页的纯函数：名字、从文件名猜名字、选要装的包、回车和 Tab 的缩进。

import { expect, test } from "@playwright/test";
import {
    downloadCommand,
    enterEdit,
    pickWheels,
    scriptNameError,
    scriptNameOf,
    tabEdit,
    type TextEdit,
} from "../../src/python";

test("名字的规则和服务一样", () => {
    for (const good of ["a", "dark_spots", "v2", "a".repeat(48)]) {
        expect(scriptNameError(good), good).toBeNull();
    }
    for (const bad of ["", "2d", "_a", "Dark", "暗点", "a-b", "a.b", "class", "a".repeat(49)]) {
        expect(scriptNameError(bad), bad).not.toBeNull();
    }
});

test("选要装的 .whl：软件自带的跳过，同名的留后选的", () => {
    const file = (name: string, size = 1) => ({ name, size });
    const numpy = file("numpy-2.5.5-cp312-cp312-win_amd64.whl");
    const cv = file("opencv_python_headless-5.1.0.95-cp37-abi3-win_amd64.whl");
    const scipy = file("scipy-1.16.0-cp312-cp312-win_amd64.whl");
    const again = file(scipy.name, 2);
    expect(pickWheels([numpy, scipy, cv, again])).toEqual({ wheels: [again], problem: null });
    expect(pickWheels([numpy]).problem).toContain("自带");
    const source = pickWheels([scipy, file("scipy-1.16.0.tar.gz")]);
    expect(source).toEqual({ wheels: [], problem: "scipy-1.16.0.tar.gz 不是 .whl 文件" });
});

test("下载命令里的 Python 版本照装着的写", () => {
    expect(downloadCommand("3.13.2", "scipy")).toBe(
        "python -m pip download scipy -d wheels --only-binary=:all: " +
            "--platform win_amd64 --python-version 3.13",
    );
});

test("从文件名猜名字", () => {
    expect(scriptNameOf("dark_spots.py")).toBe("dark_spots");
    expect(scriptNameOf("Dark-Spots (1).PY")).toBe("dark_spots_1");
    expect(scriptNameOf("2024 找黑点 v3.py")).toBe("v3");
    expect(scriptNameOf("找黑点.py")).toBe("");
});

// 用 | 标光标，用 [ ] 标选中的一段。
function run(marked: string, edit: (text: string, a: number, b: number) => TextEdit | null) {
    const text = marked.replace(/[[\]|]/g, "");
    const at = marked.indexOf("|");
    const start = at >= 0 ? at : marked.indexOf("[");
    const end = at >= 0 ? at : marked.indexOf("]") - 1;
    const e = edit(text, start, end);
    if (e === null) return null;
    const next = text.slice(0, e.from) + e.text + text.slice(e.to);
    const [a, b] = e.select;
    return a === b
        ? `${next.slice(0, a)}|${next.slice(a)}`
        : `${next.slice(0, a)}[${next.slice(a, b)}]${next.slice(b)}`;
}

test("回车照上一行缩进，冒号后面多缩进一级", () => {
    expect(run("a = 1|", enterEdit)).toBe("a = 1\n|");
    expect(run("    a = 1|\nb", enterEdit)).toBe("    a = 1\n    |\nb");
    expect(run("  def f():  # 说明|", enterEdit)).toBe("  def f():  # 说明\n      |");
});

test("Tab 补到 4 的倍数，选中几行时整段缩进、退回", () => {
    const tab = (t: string, a: number, b: number) => tabEdit(t, a, b, false);
    const back = (t: string, a: number, b: number) => tabEdit(t, a, b, true);
    expect(run("|a", tab)).toBe("    |a");
    expect(run("x\nab|", tab)).toBe("x\nab  |");
    expect(run("a\n[b\n\nc]\nd", tab)).toBe("a\n    [b\n\n    c]\nd");
    // 选到下一行开头：不动下一行。
    expect(run("[a\n]b", tab)).toBe("    [a\n]b");
    expect(run("      a|", back)).toBe("  a|");
    expect(run("  [  a\n\tb]\nc", back)).toBe("[a\nb]\nc");
    expect(run("a|", back)).toBeNull();
});
