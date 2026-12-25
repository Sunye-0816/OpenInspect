// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 拍照方式和工位文件里相机的参数互相换。

import { expect, test } from "@playwright/test";
import {
    type Capture,
    captureOf,
    droppedFeatures,
    isLineName,
    pairingAdvice,
    withCapture,
} from "../../src/captureMode";

type Features = [string, string][];

function file(features: Features | null, camera: Record<string, unknown> = {}) {
    const list = features?.map(([name, value]) => ({ name, value }));
    const own = { driver: "acquire.aravis", id: "1.2.3.4", ...camera };
    return {
        format: "openinspect.station",
        version: 1,
        stations: [
            { id: "side", flow: "side.json", cameras: [{ driver: "d", id: "2" }] },
            {
                id: "top",
                flow: "top.json",
                cameras: [list === undefined ? own : { ...own, features: list }],
            },
        ],
    };
}

const modeOf = (features: Features | null, camera = {}) =>
    captureOf(file(features, camera), "top")?.mode ?? null;

const FREE: Capture = { mode: "free", line: "", selector: "FrameStart" };
const WIRE: Capture = { mode: "wire", line: "Line1", selector: "FrameStart" };
const COMMAND: Capture = { mode: "command", line: "", selector: "FrameStart" };

test("认出现在是哪一种；没设过的、界面设不出来的是 null", () => {
    expect(modeOf(null)).toBeNull();
    expect(modeOf([["ExposureTime", "5000"]])).toBeNull();
    expect(modeOf([["TriggerMode", "Off"]])).toBe("free");
    expect(modeOf(null, { trigger: "command" })).toBe("command");
    expect(modeOf(null, { trigger: "camera" })).toBeNull();
    const wired: Features = [
        ["TriggerSelector", "FrameBurstStart"],
        ["TriggerMode", "On"],
        ["TriggerSource", "Line0"],
    ];
    expect(captureOf(file(wired), "top")).toEqual({
        mode: "wire",
        line: "Line0",
        selector: "FrameBurstStart",
    });
    expect(captureOf(file(wired.slice(1)), "top")).toMatchObject({ mode: "wire", selector: "" });
    // 别的选择器先关掉，再开帧触发。
    const both: Features = [
        ["TriggerSelector", "AcquisitionStart"],
        ["TriggerMode", "Off"],
        ["TriggerSelector", "FrameStart"],
        ["TriggerMode", "On"],
        ["TriggerSource", "Line2"],
    ];
    expect(captureOf(file(both), "top")).toEqual({ ...WIRE, line: "Line2" });
    // 软件定时触发，两个选择器都开着，没写接在哪。
    const software: Features = [
        ["TriggerMode", "On"],
        ["TriggerSource", "Software"],
    ];
    expect(modeOf(software)).toBeNull();
    expect(modeOf(software, { software_trigger_interval_ms: 500 })).toBeNull();
    expect(modeOf([["TriggerMode", "On"]])).toBeNull();
    expect(modeOf([...wired, ...both])).toBeNull();
    // 手改坏的文件。
    for (const bad of [null, 3, {}, { stations: [{ id: "top" }] }, { stations: "x" }]) {
        expect(captureOf(bad, "top")).toBeNull();
        expect(withCapture(bad, "top", FREE)).toEqual(bad);
    }
});

test("换拍照方式：只动触发的几个参数，别的参数、别的工位原样", () => {
    const before = file(
        [
            ["PixelFormat", "Mono8"],
            ["TriggerSelector", "FrameStart"],
            ["TriggerMode", "On"],
            ["TriggerSource", "Line0"],
            ["TriggerDelay", "200"],
            ["ExposureTime", "5000"],
        ],
        { buffer_count: 4 },
    );
    const copy = structuredClone(before);
    const after = (capture: Capture) => {
        const next = withCapture(before, "top", capture) as typeof before;
        expect(next.stations[0]).toEqual(before.stations[0]);
        expect(captureOf(next, "top")).toEqual(capture);
        const { features, ...rest } = next.stations[1]!.cameras[0]! as Record<string, unknown> & {
            features?: { name: string; value: string }[];
        };
        return { rest, features: features?.map((f) => `${f.name}=${f.value}`) };
    };
    const own = { driver: "acquire.aravis", id: "1.2.3.4", buffer_count: 4 };
    expect(after(FREE)).toEqual({
        rest: own,
        features: ["PixelFormat=Mono8", "TriggerMode=Off", "ExposureTime=5000"],
    });
    expect(after(WIRE)).toEqual({
        rest: own,
        features: [
            "PixelFormat=Mono8",
            "TriggerSelector=FrameStart",
            "TriggerMode=On",
            "TriggerSource=Line1",
            "TriggerDelay=200",
            "ExposureTime=5000",
        ],
    });
    expect(after({ ...WIRE, selector: "" }).features).toContain("TriggerMode=On");
    expect(after(COMMAND)).toEqual({
        rest: { ...own, trigger: "command" },
        features: ["PixelFormat=Mono8", "ExposureTime=5000"],
    });
    expect(before).toEqual(copy); // 传进去的不改
    expect(droppedFeatures(before, "top", "free")).toEqual(["TriggerDelay"]);
    expect(droppedFeatures(before, "top", "wire")).toEqual([]);
});

test("没写过参数的：关触发放最前面，开触发放最后面，空的不写", () => {
    const names = (features: Features | null, capture: Capture, camera = {}) => {
        const next = withCapture(file(features, camera), "top", capture) as ReturnType<typeof file>;
        const list = next.stations[1]!.cameras[0]! as { features?: { name: string }[] };
        return list.features?.map((f) => f.name);
    };
    const exposure: Features = [["ExposureTime", "5000"]];
    expect(names(exposure, FREE)).toEqual(["TriggerMode", "ExposureTime"]);
    expect(names(exposure, WIRE)).toEqual([
        "ExposureTime",
        "TriggerSelector",
        "TriggerMode",
        "TriggerSource",
    ]);
    expect(names(null, COMMAND)).toBeUndefined();
    // 从等信号、软件定时换回来，那两个键去掉。
    for (const camera of [{ trigger: "command" }, { software_trigger_interval_ms: 500 }]) {
        const next = withCapture(file(null, camera), "top", FREE) as ReturnType<typeof file>;
        expect(next.stations[1]!.cameras[0]).toEqual({
            driver: "acquire.aravis",
            id: "1.2.3.4",
            features: [{ name: "TriggerMode", value: "Off" }],
        });
    }
});

test("输入点的名字", () => {
    for (const ok of ["Line0", "Line1", "OptoIn_1"]) expect(isLineName(ok)).toBe(true);
    for (const bad of ["", "1", "Line 1", "Software", "线1"]) expect(isLineName(bad)).toBe(false);
});

test("多相机同拍，接线的输入点可不同，拍照方式不同时先让人选", () => {
    const multi = {
        version: 2,
        stations: [
            {
                id: "box",
                cameras: [
                    { id: "a", input: "a", trigger: "command" },
                    { id: "b", input: "b", software_trigger_interval_ms: 1000 },
                ],
            },
        ],
    };
    expect(captureOf(multi, "box")).toBeNull();
    const wired = withCapture(multi, "box", { ...WIRE, lines: ["Line2", "Line4"], windowMs: 28 });
    expect(captureOf(wired, "box")).toEqual({
        ...WIRE,
        line: "Line2",
        lines: ["Line2", "Line4"],
        windowMs: 28,
    });
    const timed = withCapture(wired, "box", { ...COMMAND, mode: "timer", interval: 275 });
    expect(captureOf(timed, "box")).toMatchObject({ mode: "timer", interval: 275 });
    expect(timed).toEqual({
        version: 2,
        stations: [
            {
                id: "box",
                cameras: [
                    { id: "a", input: "a", software_trigger_interval_ms: 275 },
                    { id: "b", input: "b", software_trigger_interval_ms: 275 },
                ],
            },
        ],
    });
    expect(captureOf(withCapture(timed, "box", COMMAND), "box")).toEqual(COMMAND);
});

test("配对窗口填多少：没量到时说明，量到的留一位小数，太大时提醒", () => {
    const pairing = (max: number | null, min: number | null) => ({
        window_ms: 50,
        max_offset_ms: max,
        min_interval_ms: min,
    });
    const none = pairingAdvice(null, 50);
    expect(none.tooWide).toBe(false);
    expect(none.text).toContain("接线触发运行过一次以后才量得到");
    expect(pairingAdvice(pairing(null, null), 50)).toEqual(none);
    expect(pairingAdvice(pairing(12.123456, 480.25), 50)).toEqual({
        text: "上次运行量到：几张图最多差 12.1 毫秒，两件最短隔 480.3 毫秒。建议窗口 13～240 毫秒。",
        tooWide: false,
    });
    // 正好两倍不算太大；每次都没凑齐时只量得到间隔。
    expect(pairingAdvice(pairing(null, 100), 50).tooWide).toBe(false);
    const wide = pairingAdvice(pairing(null, 99), 50);
    expect(wide.tooWide).toBe(true);
    expect(wide.text).toMatch(/^上次运行量到：两件最短隔 99\.0 毫秒。窗口要/);
    expect(pairingAdvice(pairing(40, 60), 50).text).toContain("没有合适的窗口");
});
