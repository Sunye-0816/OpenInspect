// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 参数面板的纯函数：参数用什么输入、现在的值（文件里写了用文件的，没写用默认值）、值的问题（同服务加载流程
// 的规则）、算子没有的参数、输入框里的文字变成参数值。

import { expect, test } from "@playwright/test";
import type { OperatorInfo, ParamInfo } from "../../src/api/types";
import {
    paramKind,
    paramProblem,
    paramState,
    paramText,
    parseParamText,
    rangeText,
    unknownParams,
} from "../../src/flow/params";

function param(p: Partial<ParamInfo> & Pick<ParamInfo, "name" | "type">): ParamInfo {
    return {
        label: "",
        description: "",
        default: "",
        unit: "",
        choices: [],
        advanced: false,
        ...p,
    };
}

const LENGTH = param({ name: "length", type: "double", default: 100, min: 3, max: 100000 });
const EDGES = param({ name: "max_edges", type: "std::int64_t", default: 1, min: 1, max: 16 });
const SUBPIXEL = param({ name: "subpixel", type: "bool", default: true });
const POLARITY = param({
    name: "polarity",
    type: "std::string",
    default: "any",
    choices: [
        { value: "dark_to_light", label: "暗到亮" },
        { value: "any", label: "都可以" },
    ],
});
const TEMPLATE = param({ name: "template_path", type: "std::string" });
const NOTE = param({ name: "note", type: "std::string" });

test("参数用什么输入：按类型、可选值、名字", () => {
    expect(paramKind(SUBPIXEL)).toBe("bool");
    expect(paramKind(EDGES)).toBe("int");
    expect(paramKind(LENGTH)).toBe("double");
    expect(paramKind(POLARITY)).toBe("choice");
    expect(paramKind(TEMPLATE)).toBe("path");
    expect(paramKind(NOTE)).toBe("text");
    expect(paramKind(param({ name: "m", type: "cv::Mat" }))).toBe("unknown");
});

test("范围：声明了 min < max 才有", () => {
    expect(rangeText(LENGTH)).toBe("3 ~ 100000");
    expect(rangeText(param({ name: "x", type: "double", default: 0 }))).toBeNull();
    expect(rangeText(param({ name: "x", type: "double", default: 0, min: 2, max: 2 }))).toBeNull();
    expect(rangeText(param({ name: "x", type: "double", default: 0, min: -0.5, max: 0.5 }))).toBe(
        "-0.5 ~ 0.5",
    );
});

test("值的问题：同服务加载流程（类型、可选值、范围含两头）", () => {
    expect(paramProblem(SUBPIXEL, false)).toBeNull();
    expect(paramProblem(SUBPIXEL, "yes")).toBe("要是开关（true 或 false）");
    expect(paramProblem(EDGES, 16)).toBeNull();
    expect(paramProblem(EDGES, 17)).toBe("超出范围 1 ~ 16");
    expect(paramProblem(EDGES, 2.5)).toBe("要是整数");
    expect(paramProblem(EDGES, "3")).toBe("要是整数");
    const bigInt = param({ name: "seed", type: "std::int64_t", default: 0 });
    expect(paramProblem(bigInt, 9007199254740991)).toBeNull();
    expect(paramProblem(bigInt, -9007199254740991)).toBeNull();
    expect(paramProblem(bigInt, 9007199254740992)).toContain("2^53");
    expect(paramProblem(bigInt, -9007199254740992)).toContain("2^53");
    expect(paramProblem(LENGTH, 3)).toBeNull();
    expect(paramProblem(LENGTH, 2.99)).toBe("超出范围 3 ~ 100000");
    expect(paramProblem(LENGTH, "x")).toBe("要是数字");
    expect(paramProblem(param({ name: "x", type: "double", default: 0 }), -1e9)).toBeNull();
    expect(paramProblem(POLARITY, "any")).toBeNull();
    expect(paramProblem(POLARITY, "both")).toBe("“both”不在可选值里");
    expect(paramProblem(POLARITY, 1)).toBe("要是文字");
    expect(paramProblem(TEMPLATE, "a.png")).toBeNull();
    expect(paramProblem(NOTE, 3)).toBe("要是文字");
    // 界面不认识的类型不查。
    expect(paramProblem(param({ name: "m", type: "cv::Mat" }), 3)).toBeNull();
});

test("现在的值：文件里写了用文件的，没写用默认值；算子没有的参数", () => {
    const content = {
        nodes: [
            { id: "caliper", op: "measure.caliper", params: { length: 250, legacy: 1 } },
            { id: "bare", op: "measure.caliper" },
            { id: "odd", op: "measure.caliper", params: [1, 2] },
        ],
    };
    expect(paramState(content, "caliper", LENGTH)).toEqual({
        value: 250,
        written: true,
        problem: null,
    });
    expect(paramState(content, "caliper", EDGES)).toEqual({
        value: 1,
        written: false,
        problem: null,
    });
    // 没写 params、params 不是对象、没有这个节点：都按没写。
    expect(paramState(content, "bare", LENGTH).value).toBe(100);
    expect(paramState(content, "odd", LENGTH).written).toBe(false);
    expect(paramState(content, "nope", LENGTH).written).toBe(false);

    const info = { params: [LENGTH, EDGES] } as OperatorInfo;
    expect(unknownParams(content, "caliper", info)).toEqual(["legacy"]);
    expect(unknownParams(content, "bare", info)).toEqual([]);
});

test("输入框里的文字变成参数值", () => {
    expect(parseParamText(EDGES, " 42 ")).toEqual({ ok: true, value: 42 });
    expect(parseParamText(EDGES, "-3")).toEqual({ ok: true, value: -3 });
    expect(parseParamText(EDGES, "+5")).toEqual({ ok: true, value: 5 });
    for (const bad of ["2.5", "", "1e3", "abc"]) {
        expect(parseParamText(EDGES, bad)).toEqual({ ok: false, error: "要填整数" });
    }
    expect(parseParamText(EDGES, "9007199254740993")).toEqual({ ok: false, error: "数太大了" });
    // 超出范围照样接受，由 paramProblem 标红。
    expect(parseParamText(EDGES, "100")).toEqual({ ok: true, value: 100 });

    expect(parseParamText(LENGTH, "1.5")).toEqual({ ok: true, value: 1.5 });
    expect(parseParamText(LENGTH, " -2 ")).toEqual({ ok: true, value: -2 });
    expect(parseParamText(LENGTH, "1e3")).toEqual({ ok: true, value: 1000 });
    for (const bad of ["", "  ", "abc", "Infinity", "1,5"]) {
        expect(parseParamText(LENGTH, bad)).toEqual({ ok: false, error: "要填数字" });
    }

    // 文字、路径原样，不去空格。
    expect(parseParamText(NOTE, " a ")).toEqual({ ok: true, value: " a " });
    expect(parseParamText(TEMPLATE, "模板/a.png")).toEqual({ ok: true, value: "模板/a.png" });

    expect(paramText("a")).toBe("a");
    expect(paramText(1.5)).toBe("1.5");
    expect(paramText(true)).toBe("true");
    expect(paramText({ x: 1 })).toBe('{"x":1}');
    expect(paramText(undefined)).toBe("");
});
