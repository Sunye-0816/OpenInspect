// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Python 算子（接口文档 3.32）给界面用的纯函数。

import { type ApiError, describeError } from "./api/errors";
import type { PythonOperator, PythonState } from "./api/types";

export const PYTHON_PREFIX = "python.";
// 服务收的脚本最大 1 MiB。
export const MAX_SCRIPT_BYTES = 1024 * 1024;

const KEYWORDS = new Set(
    (
        "and as assert async await break class continue def del elif else except finally for from " +
        "global if import in is lambda nonlocal not or pass raise return try while with yield"
    ).split(" "),
);

// 名字不能用的原因；能用时为 null。规则同服务。
export function scriptNameError(name: string): string | null {
    if (name === "") return "要填名字";
    if (!/^[a-z][a-z0-9_]*$/.test(name)) return "只能用小写字母、数字和下划线，字母开头";
    if (name.length > 48) return "最多 48 个字符";
    return KEYWORDS.has(name) ? `${name} 是 Python 自己用的词，换一个` : null;
}

// 从传上来的文件名猜一个能用的名字：Dark-Spots (1).py → dark_spots_1。猜不出来时为空。
export function scriptNameOf(fileName: string): string {
    return fileName
        .replace(/\.py$/i, "")
        .toLowerCase()
        .replace(/[^a-z0-9]+/g, "_")
        .replace(/^[_0-9]+|_+$/g, "")
        .slice(0, 48);
}

// 用不了、没用上的原因；没问题时为 null。
export function scriptProblemText(script: PythonOperator): string | null {
    if (script.problem === null) return null;
    if (script.problem.code === "not_loaded") {
        return "这个文件是在界面外面拷进来、改过的，还没用上。打开存一次，或者重启服务。";
    }
    const where = script.problem.line === null ? "" : `第 ${script.problem.line} 行：`;
    return `脚本有错，流程里用不了。${where}${script.problem.message}`;
}

export function versionsText({ versions }: PythonState): string {
    const parts = [
        ["Python", versions.python],
        ["numpy", versions.numpy],
        ["OpenCV", versions.opencv],
    ];
    return parts
        .filter(([, version]) => version != null)
        .map(([name, version]) => `${name} ${version}`)
        .join("、");
}

// 存的时候服务查出来的错：哪一行（不知道时为 null）、一句话、Python 的完整报错。
export interface ScriptError {
    line: number | null;
    message: string;
    traceback: string;
}

// 不是脚本的错（别人改过、连不上等）时为 null。
export function scriptErrorOf(e: ApiError): ScriptError | null {
    if (e.reason !== "bad_script") return null;
    const { error } = e.body as { error: { line?: number | null; traceback?: string } };
    return { line: error.line ?? null, message: e.message, traceback: error.traceback ?? "" };
}

// 软件自带的包，按 .whl 文件名开头的写法。下载别的包时会一起下到，不用装。
const BUNDLED_PACKAGES = new Set(["numpy", "opencv_python", "opencv_python_headless"]);

// 选中的文件里要装的 .whl。同一个文件选了两次的只留新的；软件自带的跳过，不算错。
export function pickWheels<T extends { name: string }>(
    files: readonly T[],
): { wheels: T[]; problem: string | null } {
    const wheels = new Map<string, T>();
    for (const file of files) {
        if (!/\.whl$/i.test(file.name)) {
            return { wheels: [], problem: `${file.name} 不是 .whl 文件` };
        }
        const name = file.name.split("-")[0]!.toLowerCase();
        if (!BUNDLED_PACKAGES.has(name)) wheels.set(file.name, file);
    }
    const problem = wheels.size === 0 ? "选的都是软件自带的包，不用装" : null;
    return { wheels: [...wheels.values()], problem };
}

// 在能上网的电脑上下载包的命令。产品只在 Windows 上带 Python。
export function downloadCommand(python: string | undefined, name: string): string {
    const version = (python ?? "3.12").split(".").slice(0, 2).join(".");
    return (
        `python -m pip download ${name} -d wheels --only-binary=:all: ` +
        `--platform win_amd64 --python-version ${version}`
    );
}

export function packageErrorText(e: ApiError): string {
    const error = (e.body as { error?: { missing?: string[]; needed_by?: string[] } } | null)
        ?.error;
    switch (e.reason) {
        case "bad_package":
            return `这个包装不了：${e.message}`;
        case "missing_packages":
            return `还缺别的包：${(error?.missing ?? []).join("、")}。也下载好，再选上一起装。`;
        case "package_in_use":
            return `${(error?.needed_by ?? []).join("、")} 要用它，先删那个`;
        default:
            return describeError(e);
    }
}

export interface TextEdit {
    from: number; // 换掉 [from, to) 这一段
    to: number;
    text: string;
    select: [number, number]; // 换完以后选中哪一段
}

const INDENT = "    ";

function lineStart(text: string, at: number): number {
    return text.lastIndexOf("\n", at - 1) + 1;
}

// 回车：新的一行照上一行缩进，上一行是冒号结尾的再缩进一级。
export function enterEdit(text: string, start: number, end: number): TextEdit {
    const line = text.slice(lineStart(text, start), start);
    const indent = /^[ \t]*/.exec(line)?.[0] ?? "";
    const opens = /:\s*(#.*)?$/.test(line);
    const insert = "\n" + indent + (opens ? INDENT : "");
    const at = start + insert.length;
    return { from: start, to: end, text: insert, select: [at, at] };
}

// Tab：没选中时补到 4 的倍数列；选中几行时整段缩进。Shift+Tab（back）往回退一级。
export function tabEdit(text: string, start: number, end: number, back: boolean): TextEdit | null {
    const first = lineStart(text, start);
    if (!back && start === end) {
        const pad = INDENT.slice((start - first) % INDENT.length);
        return {
            from: start,
            to: start,
            text: pad,
            select: [start + pad.length, start + pad.length],
        };
    }
    // 选到下一行开头的，不算那一行。
    const until = end > start && text[end - 1] === "\n" ? end - 1 : end;
    const next = text.indexOf("\n", until);
    const to = next < 0 ? text.length : next;
    const old = text.slice(first, to).split("\n");
    const lines = old.map((line) =>
        back ? line.replace(/^( {1,4}|\t)/, "") : line === "" ? line : INDENT + line,
    );
    const changed = lines.join("\n");
    if (changed.length === to - first) return null;
    const moved = lines[0]!.length - old[0]!.length;
    const from = Math.max(first, start + moved);
    const select: [number, number] =
        start === end ? [from, from] : [from, end + changed.length - (to - first)];
    return { from: first, to, text: changed, select };
}
