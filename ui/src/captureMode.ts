// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 工位的拍照方式（任务 034）：连续出图、接线触发、等信号拍照。存在工位文件里相机的 trigger 和 features
// （ARCHITECTURE.md 的“工位文件”）。这里从文件里认出是哪一种，选好以后改成新的内容，别的参数不动。

export type CaptureMode = "free" | "wire" | "command";

export interface Capture {
    mode: CaptureMode;
    // 接线触发用的：相机的哪个输入点（TriggerSource）、触发什么（TriggerSelector，空的是不设）。
    line: string;
    selector: string;
}

export const CAPTURE_TEXT: Record<CaptureMode, string> = {
    free: "连续出图",
    wire: "接线触发",
    command: "等信号拍照",
};

const SELECTOR = "TriggerSelector";
const MODE = "TriggerMode";
const SOURCE = "TriggerSource";
// 只有接线触发用得上的参数：换成别的方式时留着，有的相机设不进去，打不开。
const WIRE_ONLY = ["TriggerActivation", "TriggerDelay", "TriggerDelayAbs", "TriggerDelayRaw"];

type Fields = Record<string, unknown>;
interface Feature {
    name: string;
    value: string;
}

function isRecord(v: unknown): v is Fields {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

function stationOf(content: unknown, station: string): Fields | null {
    if (!isRecord(content) || !Array.isArray(content.stations)) return null;
    const found = (content.stations as unknown[]).find((s) => isRecord(s) && s.id === station);
    return isRecord(found) ? found : null;
}

// 版本 1 的工位文件每个工位正好一台相机。
function cameraOf(content: unknown, station: string): Fields | null {
    const cameras = stationOf(content, station)?.cameras;
    const camera: unknown = Array.isArray(cameras) ? cameras[0] : undefined;
    return isRecord(camera) ? camera : null;
}

function featuresOf(camera: Fields): Feature[] {
    const list: unknown = camera.features;
    if (!Array.isArray(list)) return [];
    return (list as unknown[]).filter(
        (f): f is Feature =>
            isRecord(f) && typeof f.name === "string" && typeof f.value === "string",
    );
}

// 相机的输入点，例如 Line1。
export function isLineName(text: string): boolean {
    return /^[A-Za-z]\w*$/.test(text) && text !== "Software";
}

// 现在的拍照方式。没设过（按相机里存的），或者不是界面设得出来的（例如软件定时触发）时为 null。
export function captureOf(content: unknown, station: string): Capture | null {
    const camera = cameraOf(content, station);
    if (camera === null) return null;
    const capture: Capture = { mode: "command", line: "", selector: "FrameStart" };
    if (camera.trigger === "command") return capture;
    if (typeof camera.software_trigger_interval_ms === "number") {
        if (camera.software_trigger_interval_ms > 0) return null;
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
    const camera = cameraOf(content, station);
    if (camera === null || mode === "wire") return [];
    return [...new Set(featuresOf(camera).map((f) => f.name))].filter((n) => WIRE_ONLY.includes(n));
}

// 工位文件换成新的拍照方式以后的内容。触发的几个参数放在原来的位置，没写过时：关触发放最前面（开着的时候
// 有的参数设不了），开触发放最后面。
export function withCapture(content: unknown, station: string, capture: Capture): unknown {
    const next = structuredClone(content);
    const camera = cameraOf(next, station);
    if (camera === null) return next;
    const { mode } = capture;
    delete camera.trigger;
    delete camera.software_trigger_interval_ms;
    if (mode === "command") camera.trigger = "command";

    const added: Feature[] = [];
    if (mode === "free") added.push({ name: MODE, value: "Off" });
    if (mode === "wire") {
        if (capture.selector !== "") added.push({ name: SELECTOR, value: capture.selector });
        added.push({ name: MODE, value: "On" }, { name: SOURCE, value: capture.line });
    }
    const old = featuresOf(camera);
    const ours = [SELECTOR, MODE, SOURCE];
    const at = old.findIndex((f) => ours.includes(f.name) || WIRE_ONLY.includes(f.name));
    const dropped = mode === "wire" ? ours : [...ours, ...WIRE_ONLY];
    const keep = (list: Feature[]) => list.filter((f) => !dropped.includes(f.name));
    const split = at >= 0 ? at : mode === "free" ? 0 : old.length;
    const features = [...keep(old.slice(0, split)), ...added, ...keep(old.slice(split))];
    if (features.length > 0) camera.features = features;
    else delete camera.features;
    return next;
}
