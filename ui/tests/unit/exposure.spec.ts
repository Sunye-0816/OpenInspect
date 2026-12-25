// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 调曝光：调好的值怎么写进工位文件，滑块怎么换算，填的数对不对，出错了怎么说。

import { expect, test } from "@playwright/test";
import { ApiError } from "../../src/api/errors";
import type { TuneItem } from "../../src/api/types";
import {
    brightnessText,
    exposureNote,
    fromPosition,
    grabTimeoutOf,
    labelOf,
    parseValue,
    sliderRange,
    toPosition,
    tuneCameras,
    type TuneEdits,
    tuneProblem,
    withTuned,
} from "../../src/exposure";

type Features = [string, string][];

const camera = (features: Features | null, more: Record<string, unknown> = {}) => ({
    driver: "acquire.aravis",
    id: "Basler-1",
    ...more,
    ...(features === null ? {} : { features: features.map(([name, value]) => ({ name, value })) }),
});
const file = (...cameras: unknown[]) => ({
    format: "openinspect.station",
    stations: [
        { id: "side", cameras: [camera([["ExposureTime", "1"]])] },
        { id: "top", grab_timeout_ms: 3000, cameras },
    ],
});
function featuresOf(content: unknown, n = 0, station = 1): Features {
    const f = content as {
        stations: { cameras: { features?: { name: string; value: string }[] }[] }[];
    };
    return (f.stations[station]!.cameras[n]!.features ?? []).map((x) => [x.name, x.value]);
}

const EXPOSURE = { feature: "ExposureTime", autoFeature: "ExposureAuto", value: 8000 };
const GAIN = { feature: "Gain", autoFeature: "GainAuto", value: 3.5 };
const one = (edits: TuneEdits, input = "image") => new Map([[input, edits]]);

test("原来没写曝光：加在后面，先关自动再设值，别的参数和别的工位不动", () => {
    const before = file(camera([["TriggerMode", "Off"]]));
    const after = withTuned(before, "top", one({ exposure: EXPOSURE, gain: GAIN }));
    expect(featuresOf(after)).toEqual([
        ["TriggerMode", "Off"],
        ["ExposureAuto", "Off"],
        ["ExposureTime", "8000"],
        ["GainAuto", "Off"],
        ["Gain", "3.5"],
    ]);
    expect(featuresOf(after, 0, 0)).toEqual([["ExposureTime", "1"]]);
    expect(featuresOf(before)).toEqual([["TriggerMode", "Off"]]);

    expect(featuresOf(withTuned(file(camera(null)), "top", one({ exposure: EXPOSURE })))).toEqual([
        ["ExposureAuto", "Off"],
        ["ExposureTime", "8000"],
    ]);
});

test("原来写过：在原来的位置改，关自动总在设值前面", () => {
    const content = file(
        camera([
            ["ExposureTime", "100"],
            ["Width", "640"],
            ["ExposureAuto", "Continuous"],
        ]),
    );
    expect(featuresOf(withTuned(content, "top", one({ exposure: EXPOSURE })))).toEqual([
        ["ExposureAuto", "Off"],
        ["ExposureTime", "8000"],
        ["Width", "640"],
    ]);
});

test("没有自动的相机只写值；没改过的不写", () => {
    const edits = one({ exposure: { ...EXPOSURE, autoFeature: null } });
    expect(featuresOf(withTuned(file(camera([])), "top", edits))).toEqual([
        ["ExposureTime", "8000"],
    ]);
    expect(withTuned(file(camera(null)), "top", new Map())).toEqual(file(camera(null)));
});

test("每个 GainSelector 各写了一个增益：改最后选中的那个", () => {
    const content = file(
        camera([
            ["GainSelector", "AnalogAll"],
            ["Gain", "1"],
            ["GainSelector", "DigitalAll"],
            ["Gain", "2"],
        ]),
    );
    expect(featuresOf(withTuned(content, "top", one({ gain: GAIN })))).toEqual([
        ["GainSelector", "AnalogAll"],
        ["GainAuto", "Off"],
        ["Gain", "1"],
        ["GainSelector", "DigitalAll"],
        ["Gain", "3.5"],
    ]);
});

test("几台相机的工位：按 input 写到各自的相机上", () => {
    const content = file(camera([], { input: "front" }), camera([], { input: "back" }));
    expect(tuneCameras(content, "top").map((c) => c.input)).toEqual(["front", "back"]);
    const after = withTuned(content, "top", one({ exposure: EXPOSURE }, "back"));
    expect(featuresOf(after, 0)).toEqual([]);
    expect(featuresOf(after, 1)).toHaveLength(2);
});

test("从工位文件里取相机和等图的时间", () => {
    expect(tuneCameras(file(camera(null)), "top")).toEqual([{ input: "image", id: "Basler-1" }]);
    expect(tuneCameras(file(), "top")).toEqual([]);
    expect(tuneCameras(null, "top")).toEqual([]);
    expect(grabTimeoutOf(file(), "top")).toBe(3000);
    expect(grabTimeoutOf(file(), "side")).toBe(1000);
});

const item = (more: Partial<TuneItem> = {}): TuneItem => ({
    feature: "ExposureTime",
    value: 5000,
    min: 20,
    max: 10_000_000,
    step: 0,
    unit: "us",
    auto_feature: "ExposureAuto",
    auto: "Off",
    ...more,
});

test("曝光的滑块：按倍数走，最多拉到 1 秒；现在的值更长时拉到现在的值", () => {
    const range = sliderRange("exposure", item())!;
    expect(range).toMatchObject({ low: 20, high: 1_000_000 });
    expect(sliderRange("exposure", item({ value: 3_000_000 }))?.high).toBe(3_000_000);
    expect(sliderRange("exposure", item({ max: 50_000 }))?.high).toBe(50_000);
    expect(sliderRange("exposure", item({ min: null, max: null }))).toMatchObject({
        low: 1,
        high: 1_000_000,
    });
    expect(toPosition("exposure", 100, 1, 10_000)).toBeCloseTo(0.5);
    expect(fromPosition("exposure", 0.5, 1, 10_000)).toBe(100);
    expect(fromPosition("exposure", 0, 20, 1_000_000)).toBe(20);
    expect(fromPosition("exposure", 1, 20, 1_000_000)).toBe(1_000_000);
    expect(toPosition("exposure", 5, 20, 1_000_000)).toBe(0);
    // 按一下方向键总能走动。
    for (let n = 0; n < range.steps; n++) {
        const at = (k: number) => fromPosition("exposure", k / range.steps, 20, 1_000_000);
        expect(Math.round(at(n + 1))).toBeGreaterThan(Math.round(at(n)));
    }
});

test("增益的滑块：一格 0.1，步长大的相机一格一步；没写上限时没有滑块", () => {
    const gain = item({ feature: "Gain", value: 0, min: 0, max: 24, unit: "dB" });
    expect(sliderRange("gain", gain)).toEqual({ low: 0, high: 24, steps: 240 });
    expect(sliderRange("gain", { ...gain, max: 10, step: 2 })?.steps).toBe(5);
    expect(sliderRange("gain", { ...gain, max: null })).toBeNull();
    expect(sliderRange("gain", { ...gain, max: 0 })).toBeNull();
    expect(fromPosition("gain", 1 / 240, 0, 24)).toBe(0.1);
    expect(toPosition("gain", 12, 0, 24)).toBe(0.5);
});

test("填的数：不是数、超出范围时说明原因", () => {
    expect(parseValue(" 8000 ", item())).toEqual({ value: 8000 });
    expect(parseValue("", item())).toEqual({ problem: "要填一个数" });
    expect(parseValue("8ms", item())).toEqual({ problem: "要填一个数" });
    expect(parseValue("5", item())).toEqual({ problem: "最小 20" });
    expect(parseValue("99999999", item())).toEqual({ problem: "最大 10000000" });
    expect(parseValue("0.5", item({ min: null, max: null }))).toEqual({ value: 0.5 });
});

test("写在格子上面和旁边的字", () => {
    expect(labelOf("exposure", item())).toBe("曝光时间（微秒）");
    expect(labelOf("gain", item({ feature: "Gain", unit: "dB" }))).toBe("增益（dB）");
    expect(labelOf("gain", item({ feature: "Gain", unit: "" }))).toBe("增益");
    expect(labelOf("gain", item({ feature: "GainRaw", unit: "" }))).toBe("增益（GainRaw）");
    expect(exposureNote(item(), 800)).toBe("");
    expect(exposureNote(item(), 12_500)).toBe("= 12.5 毫秒");
    expect(exposureNote(item(), 2_000_000)).toBe("= 2 秒");
    expect(exposureNote(item({ feature: "ExposureTimeRaw" }), 12_500)).toBe("");
    expect(brightnessText({ mean: 0.456, saturated: 0.0123 })).toBe("平均亮度 46%，过曝 1.2%");
    expect(brightnessText({ mean: 0.4, saturated: 0 })).toBe("平均亮度 40%，过曝 0.0%");
    expect(brightnessText({ mean: 0.4, saturated: 0.0001 })).toBe("平均亮度 40%，过曝不到 0.1%");
});

test("相机打不开、断开时怎么说", () => {
    const say = (status: number, code: string, reason: string) =>
        tuneProblem(new ApiError(status, code, reason, "why"));
    expect(say(0, "", "")).toBe("连不上检测服务");
    expect(say(404, "NotFound", "tune_gone")).toContain("相机已经放开了");
    expect(say(503, "Unavailable", "camera_lost")).toBe("相机断开了，看看电源和线。（why）");
    expect(say(409, "FailedPrecondition", "busy")).toBe("别人正在调相机，等调完再打开。（why）");
    expect(say(409, "FailedPrecondition", "running")).toBe("正在运行，请先停止");
    expect(say(404, "NotFound", "")).toBe("找不到这台相机，看看电源和线。（why）");
    expect(say(503, "Unavailable", "")).toBe("相机打不开，或者设不了参数。（why）");
    expect(say(403, "PermissionDenied", "")).toBe("没有权限");
});
