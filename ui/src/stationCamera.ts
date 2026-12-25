// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 从工位文件的内容里取一个工位的相机（ARCHITECTURE.md 的“工位文件”）。内容可能是手改过的，字段不对的跳过。

export type Fields = Record<string, unknown>;

// 打开相机后按顺序设的参数。
export interface Feature {
    name: string;
    value: string;
}

export function isRecord(v: unknown): v is Fields {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

export function stationsOf(content: unknown): Fields[] {
    if (!isRecord(content) || !Array.isArray(content.stations)) return [];
    return (content.stations as unknown[]).filter(isRecord);
}

// 工位的全部相机，第一台是主相机。
export function camerasOf(content: unknown, station: string): Fields[] {
    const cameras = stationsOf(content).find((s) => s.id === station)?.cameras;
    return Array.isArray(cameras) ? cameras.filter(isRecord) : [];
}

export function cameraOf(content: unknown, station: string, index = 0): Fields | null {
    return camerasOf(content, station)[index] ?? null;
}

// 相机的图进流程的哪个输入，也是界面上的相机名。没写时和服务一样当成 image。
export function inputOf(camera: Fields) {
    return typeof camera.input === "string" ? camera.input : "image";
}

export function featuresOf(camera: Fields): Feature[] {
    const list: unknown = camera.features;
    if (!Array.isArray(list)) return [];
    return (list as unknown[]).filter(
        (f): f is Feature =>
            isRecord(f) && typeof f.name === "string" && typeof f.value === "string",
    );
}
