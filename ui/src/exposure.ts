// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 调曝光（任务 042，接口文档 3.31）里不碰页面的部分：工位有哪些相机、滑块怎么换算、数怎么写、调好的值怎么写进
// 工位文件、出错了怎么说。

import { ApiError, describeError } from "./api/errors";
import type { TuneItem } from "./api/types";
import { type Feature, type Fields, featuresOf, isRecord, stationsOf } from "./stationCamera";

export type TuneKey = "exposure" | "gain";
export const TUNE_KEYS: readonly TuneKey[] = ["exposure", "gain"];

// 在界面里改过的一项：存进工位文件的就是它们。
export interface TuneEdit {
    feature: string;
    autoFeature: string | null;
    value: number;
}
export type TuneEdits = Partial<Record<TuneKey, TuneEdit>>;

function camerasOf(content: unknown, station: string): Fields[] {
    const cameras = stationsOf(content).find((s) => s.id === station)?.cameras;
    return Array.isArray(cameras) ? (cameras as unknown[]).filter(isRecord) : [];
}

const inputOf = (camera: Fields) => (typeof camera.input === "string" ? camera.input : "image");

// 工位的相机，按工位文件里的顺序，第一台是主相机。
export function tuneCameras(content: unknown, station: string): { input: string; id: string }[] {
    return camerasOf(content, station).map((c) => ({
        input: inputOf(c),
        id: typeof c.id === "string" ? c.id : "",
    }));
}

// 工位等图最多等多少毫秒；没写时服务用 1000。
export function grabTimeoutOf(content: unknown, station: string): number {
    const value = stationsOf(content).find((s) => s.id === station)?.grab_timeout_ms;
    return typeof value === "number" ? value : 1000;
}

// 先关自动，再设值。同名的写了几遍时（例如每个 GainSelector 各一个）改最后一个，调的时候相机停在它上面。
function setFeature(features: Feature[], edit: TuneEdit): Feature[] {
    const next = features.filter((f) => f.name !== edit.autoFeature);
    const value = { name: edit.feature, value: String(edit.value) };
    const last = next.findLastIndex((f) => f.name === edit.feature);
    if (last < 0) next.push(value);
    else next[last] = value;
    if (edit.autoFeature !== null) {
        const first = next.findIndex((f) => f.name === edit.feature);
        next.splice(first, 0, { name: edit.autoFeature, value: "Off" });
    }
    return next;
}

// 工位文件写上调好的值以后的内容。edits 按相机的 input 分。
export function withTuned(
    content: unknown,
    station: string,
    edits: ReadonlyMap<string, TuneEdits>,
): unknown {
    const next = structuredClone(content);
    for (const camera of camerasOf(next, station)) {
        const edit = edits.get(inputOf(camera)) ?? {};
        for (const key of TUNE_KEYS) {
            const one = edit[key];
            if (one !== undefined) camera.features = setFeature(featuresOf(camera), one);
        }
    }
    return next;
}

// 曝光的滑块最多拉到 1 秒，再长的在格子里填：相机写的上限常常是几十秒，全放进去就很难拉准常用的那一段。
const EXPOSURE_SLIDER_MAX = 1_000_000;

const EXPOSURE_STEPS = 250;

export interface SliderRange {
    low: number;
    high: number;
    steps: number; // 分成多少格，按一下方向键走一格
}

// 滑块两头的值；相机没写明、没法画滑块时为 null。
export function sliderRange(key: TuneKey, item: TuneItem): SliderRange | null {
    const low = key === "exposure" ? Math.max(item.min ?? 1, 1) : (item.min ?? 0);
    const high =
        key === "exposure"
            ? Math.max(Math.min(item.max ?? EXPOSURE_SLIDER_MAX, EXPOSURE_SLIDER_MAX), item.value)
            : item.max;
    if (high === null || high <= low) return null;
    const steps =
        key === "exposure"
            ? EXPOSURE_STEPS
            : Math.min(1000, Math.max(1, Math.round((high - low) / Math.max(item.step, 0.1))));
    return { low, high, steps };
}

// 滑块的位置 0~1 和值互相换算。曝光从几十微秒到一秒，按倍数走：往右一样远，长一样多倍。
export function toPosition(key: TuneKey, value: number, low: number, high: number): number {
    const at =
        key === "exposure"
            ? Math.log(Math.max(value, low) / low) / Math.log(high / low)
            : (value - low) / (high - low);
    return Math.min(1, Math.max(0, at));
}

export function fromPosition(key: TuneKey, at: number, low: number, high: number): number {
    if (at <= 0) return low;
    if (at >= 1) return high;
    if (key === "exposure") {
        // 三位有效数字就够了。
        const value = Number((low * (high / low) ** at).toPrecision(3));
        return Math.min(high, Math.max(low, value));
    }
    return Math.min(high, Math.max(low, Math.round((low + (high - low) * at) * 10) / 10));
}

// 相机给的数可能带一长串小数。
export const formatValue = (value: number) => String(Math.round(value * 1000) / 1000);

// 格子里填的数；不是数、超出范围时说明原因。
export function parseValue(text: string, item: TuneItem): { value: number } | { problem: string } {
    const value = Number(text.trim());
    if (text.trim() === "" || !Number.isFinite(value)) return { problem: "要填一个数" };
    if (item.min !== null && value < item.min) return { problem: `最小 ${formatValue(item.min)}` };
    if (item.max !== null && value > item.max) return { problem: `最大 ${formatValue(item.max)}` };
    return { value };
}

// ExposureTimeRaw、GainRaw 是寄存器里的数，单位每种相机不一样。
export function labelOf(key: TuneKey, item: TuneItem): string {
    const name = key === "exposure" ? "曝光时间" : "增益";
    if (item.feature.endsWith("Raw")) return `${name}（${item.feature}）`;
    if (key === "exposure") return `${name}（微秒）`;
    return item.unit === "" ? name : `${name}（${item.unit}）`;
}

// 曝光长的时候另外写成毫秒、秒，免得数零。
export function exposureNote(item: TuneItem, value: number): string {
    if (item.feature.endsWith("Raw") || value < 1000) return "";
    return value < 1_000_000
        ? `= ${formatValue(value / 1000)} 毫秒`
        : `= ${formatValue(value / 1_000_000)} 秒`;
}

const percent = (ratio: number, digits: number) => `${(ratio * 100).toFixed(digits)}%`;

export function brightnessText(tune: { mean: number; saturated: number }): string {
    const { saturated } = tune;
    // 过曝得很少时也看得出不是 0。
    const over = saturated > 0 && saturated < 0.001 ? "不到 0.1%" : ` ${percent(saturated, 1)}`;
    return `平均亮度 ${percent(tune.mean, 0)}，过曝${over}`;
}

// 打开相机、拍的时候出的错。相机的事服务用英文写在 message 里，照原样带上，查起来有用。
export function tuneProblem(e: unknown): string {
    if (!(e instanceof ApiError)) return `出错了：${String(e)}`;
    if (e.status === 0) return describeError(e);
    switch (e.reason) {
        case "tune_gone":
            return "相机已经放开了：开始运行过，或者太久没有动静。";
        case "camera_lost":
            return `相机断开了，看看电源和线。（${e.message}）`;
        case "busy":
            return `别人正在调相机，等调完再打开。（${e.message}）`;
        case "input_not_found":
            return "工位文件里没有这台相机，请重新打开流程页。";
        case "":
            break;
        default:
            return describeError(e);
    }
    if (e.status === 401 || e.status === 403) return describeError(e);
    const why =
        e.code === "NotFound" ? "找不到这台相机，看看电源和线" : "相机打不开，或者设不了参数";
    return `${why}。（${e.message}）`;
}
