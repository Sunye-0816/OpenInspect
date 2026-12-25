// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 工位的拍照方式（任务 034）：连续出图、接线触发、等信号拍照。存在工位文件里相机的 trigger 和 features
// （ARCHITECTURE.md 的“工位文件”）。这里从文件里认出是哪一种，选好以后改成新的内容，别的参数不动。

import { camerasOf, stationsOf, type Fields, type Feature, featuresOf } from "./stationCamera";

export type CaptureMode = "free" | "wire" | "command" | "timer";

export interface Capture {
    mode: CaptureMode;
    // 接线触发用的：相机的哪个输入点（TriggerSource）、触发什么（TriggerSelector，空的是不设）。
    line: string;
    selector: string;
    lines?: string[];
    windowMs?: number;
    interval?: number;
}

export const CAPTURE_TEXT: Record<CaptureMode, string> = {
    free: "连续出图",
    timer: "定时拍照",
    wire: "接线触发",
    command: "等信号拍照",
};

const SELECTOR = "TriggerSelector";
const MODE = "TriggerMode";
const SOURCE = "TriggerSource";
// 只有接线触发用得上的参数：换成别的方式时留着，有的相机设不进去，打不开。
const WIRE_ONLY = ["TriggerActivation", "TriggerDelay", "TriggerDelayAbs", "TriggerDelayRaw"];

// 管什么时候拍的参数，由“拍照方式”设。
export function isTriggerFeature(name: string): boolean {
    return [SELECTOR, MODE, SOURCE, ...WIRE_ONLY].includes(name);
}

// 相机的输入点，例如 Line1。
export function isLineName(text: string): boolean {
    return /^[A-Za-z]\w*$/.test(text) && text !== "Software";
}

// 单台相机保持原来的识别规则。多台只有接线输入点可以不同。
export function captureOf(content: unknown, station: string): Capture | null {
    const list = camerasOf(content, station);
    const modes = list.map((c) => readMode(c, list.length > 1));
    const first = modes[0];
    if (
        !first ||
        modes.some(
            (m) =>
                m?.mode !== first.mode ||
                m.selector !== first.selector ||
                m.interval !== first.interval,
        )
    )
        return null;
    if (list.length === 1) return first;
    if (first.mode === "free") return null;
    if (first.mode !== "wire") return first;
    const win = stationsOf(content).find((s) => s.id === station)?.pair_window_ms;
    return {
        ...first,
        lines: modes.map((m) => m!.line),
        windowMs: typeof win === "number" ? win : 50,
    };
}

function readMode(camera: Fields, multi: boolean): Capture | null {
    const capture: Capture = { mode: "command", line: "", selector: "FrameStart" };
    if (camera.trigger === "command") return capture;
    if (typeof camera.software_trigger_interval_ms === "number") {
        if (camera.software_trigger_interval_ms > 0)
            return multi
                ? { ...capture, mode: "timer", interval: camera.software_trigger_interval_ms }
                : null;
    }
    // 参数按顺序设：TriggerMode、TriggerSource 管的是前面最近的 TriggerSelector 选的那一个。
    const triggers = new Map<string, { mode: string; source: string }>();
    let selector = "";
    for (const { name, value } of featuresOf(camera)) {
        if (name === SELECTOR) selector = value;
        if (name !== MODE && name !== SOURCE) continue;
        const now = triggers.get(selector) ?? { mode: "", source: "" };
        triggers.set(selector, name === MODE ? { ...now, mode: value } : { ...now, source: value });
    }
    const set = [...triggers].filter(([, t]) => t.mode !== "");
    const on = set.filter(([, t]) => t.mode === "On");
    if (set.length > 0 && on.length === 0) return { ...capture, mode: "free" };
    const [first] = on;
    if (first === undefined || on.length > 1 || !isLineName(first[1].source)) return null;
    return { mode: "wire", line: first[1].source, selector: first[0] };
}

// 换成 mode 时会去掉的、现在写着的参数，例如 TriggerDelay。
export function droppedFeatures(content: unknown, station: string, mode: CaptureMode): string[] {
    if (mode === "wire") return [];
    return [
        ...new Set(camerasOf(content, station).flatMap((c) => featuresOf(c).map((f) => f.name))),
    ].filter((n) => WIRE_ONLY.includes(n));
}

// 工位文件换成新的拍照方式以后的内容。触发的几个参数放在原来的位置，没写过时：关触发放最前面（开着的时候
// 有的参数设不了），开触发放最后面。
export function withCapture(content: unknown, station: string, capture: Capture): unknown {
    const next = structuredClone(content);
    const cameras = camerasOf(next, station);
    const entry = stationsOf(next).find((s) => s.id === station);
    if (!entry || cameras.length === 0) return next;
    if (cameras.length > 1 && capture.mode === "wire")
        entry.pair_window_ms = capture.windowMs ?? 50;
    else delete entry.pair_window_ms;
    cameras.forEach((camera, i) =>
        writeMode(camera, { ...capture, line: (capture.lines?.[i] ?? capture.line).trim() }),
    );
    return next;
}

function writeMode(camera: Fields, capture: Capture) {
    const { mode } = capture;
    delete camera.trigger;
    delete camera.software_trigger_interval_ms;
    if (mode === "timer") camera.software_trigger_interval_ms = capture.interval ?? 1000;
    if (mode === "command") camera.trigger = "command";

    const added: Feature[] = [];
    if (mode === "free") added.push({ name: MODE, value: "Off" });
    if (mode === "wire") {
        if (capture.selector !== "") added.push({ name: SELECTOR, value: capture.selector });
        added.push({ name: MODE, value: "On" }, { name: SOURCE, value: capture.line });
    }
    const old = featuresOf(camera);
    const ours = [SELECTOR, MODE, SOURCE];
    const at = old.findIndex((f) => isTriggerFeature(f.name));
    const dropped = mode === "wire" ? ours : [...ours, ...WIRE_ONLY];
    const keep = (list: Feature[]) => list.filter((f) => !dropped.includes(f.name));
    const split = at >= 0 ? at : mode === "free" ? 0 : old.length;
    const features = [...keep(old.slice(0, split)), ...added, ...keep(old.slice(split))];
    if (features.length > 0) camera.features = features;
    else delete camera.features;
}
