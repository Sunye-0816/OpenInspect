// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 工位的拍照方式（任务 034、040）：连续出图、接线触发、等信号拍照，几台相机时连续出图换成定时拍照。存在工位文件里
// 相机的 trigger、software_trigger_interval_ms 和 features（ARCHITECTURE.md 的“工位文件”）。这里从文件里认出是
// 哪一种，选好以后改成新的内容，别的参数不动。

import type { Pairing } from "./api/types";
import { camerasOf, type Feature, featuresOf, type Fields, stationsOf } from "./stationCamera";
import { formatFixed } from "./text";

export type CaptureMode = "free" | "wire" | "command" | "timer";

export interface Capture {
    mode: CaptureMode;
    // 接线触发用的：相机的哪个输入点（TriggerSource）、触发什么（TriggerSelector，空的是不设）。
    line: string;
    selector: string;
    // 下面几个只有几台相机时才有。
    lines?: string[]; // 接线触发：每台相机的输入点，次序和工位文件里的相机一样，line 是第一台的
    windowMs?: number; // 接线触发：配对窗口，工位文件的 pair_window_ms
    interval?: number; // 定时拍照：每隔多少毫秒拍一件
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

// 现在的拍照方式。没设过（按相机里存的），或者不是界面设得出来的时为 null，例如一台相机软件定时触发、几台相机各自
// 连续出图、几台设得不一样。几台相机只有接线触发的输入点可以各接各的。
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

// 从一台相机的设置认出拍照方式，multi 是工位有几台相机。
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

// 把一台相机改成 capture，line 是这一台的输入点。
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

// 按运行时量到的间隔（没运行过时 pairing 为 null）说配对窗口填多少合适；tooWide：现在填的太大，少一张图就可能把
// 前后两件凑到一起。
export function pairingAdvice(
    pairing: Pairing | null,
    windowMs: number,
): { text: string; tooWide: boolean } {
    const offset = pairing?.max_offset_ms ?? null;
    const gap = pairing?.min_interval_ms ?? null;
    const tooWide = gap !== null && gap < 2 * windowMs;
    const rule = "窗口要大于几张图先后到的时间差，小于两件最短间隔的一半。";
    if (offset === null && gap === null) {
        return { text: `${rule}这两个数接线触发运行过一次以后才量得到。`, tooWide };
    }
    const facts = [
        offset !== null && `几张图最多差 ${formatFixed(offset)} 毫秒`,
        gap !== null && `两件最短隔 ${formatFixed(gap)} 毫秒`,
    ].filter((fact) => fact !== false);
    const measured = `上次运行量到：${facts.join("，")}。`;
    if (offset === null || gap === null) return { text: measured + rule, tooWide };
    const lower = Math.floor(offset) + 1;
    const upper = Math.min(10_000, Math.ceil(gap / 2) - 1);
    const advice =
        lower <= upper
            ? `建议窗口 ${lower}～${upper} 毫秒。`
            : "没有合适的窗口：两件隔得太近，或者几张图到得太散，检查触发间隔和曝光时间。";
    return { text: measured + advice, tooWide };
}
