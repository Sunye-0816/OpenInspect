// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 给工位选相机（任务 038）：存在工位文件里相机的 driver 和 id，曝光、触发这些参数留着。

import type { CameraDevice } from "./api/types";
import { isTriggerFeature } from "./captureMode";
import { cameraOf, type Fields, featuresOf, stationsOf } from "./stationCamera";

export interface CameraRef {
    driver: string;
    id: string; // 相机的编号，网口相机也可以是 IP
}

// 查找相机时列出来的一台。
export interface FoundCamera extends CameraDevice {
    driver: string;
}

export function cameraRefOf(content: unknown, station: string): CameraRef | null {
    const camera = cameraOf(content, station);
    if (typeof camera?.driver !== "string" || typeof camera.id !== "string") return null;
    return { driver: camera.driver, id: camera.id };
}

// 工位文件里写的是不是这一台：网口相机可能写的是 IP。
export function isCamera(ref: CameraRef, found: FoundCamera): boolean {
    if (ref.driver !== found.driver) return false;
    return ref.id === found.id || (found.address !== "" && ref.id === found.address);
}

// 两处写的是不是同一台：一处写编号、一处写 IP 时，要靠查到的相机才认得出来。
export function isSameCamera(a: CameraRef, b: CameraRef, found: readonly FoundCamera[]): boolean {
    if (a.driver === b.driver && a.id === b.id) return true;
    return found.some((f) => isCamera(a, f) && isCamera(b, f));
}

// Aravis 自带的模拟相机，查找时不列出来。
export function isSimulated(id: string): boolean {
    return id.startsWith("Fake_");
}

// 别的哪个工位用着相机 camera，没有时为 null。
export function otherStationUsing(
    content: unknown,
    station: string,
    camera: CameraRef,
    found: readonly FoundCamera[],
): string | null {
    for (const { id } of stationsOf(content)) {
        if (typeof id !== "string" || id === station) continue;
        const ref = cameraRefOf(content, id);
        if (ref !== null && isSameCamera(ref, camera, found)) return id;
    }
    return null;
}

// 工位文件里写给现在这台相机的参数，例如 ExposureTime。什么时候拍的不算，那是在“拍照方式”里设的。
export function cameraFeatures(content: unknown, station: string): string[] {
    const camera = cameraOf(content, station);
    if (camera === null) return [];
    const names = featuresOf(camera).map((f) => f.name);
    return [...new Set(names)].filter((name) => !isTriggerFeature(name));
}

function setCamera(camera: Fields, ref: CameraRef): void {
    // options 是驱动自己的选项，换了驱动就用不上了。
    if (camera.driver !== ref.driver) delete camera.options;
    camera.driver = ref.driver;
    camera.id = ref.id;
}

// 工位换成相机 ref 以后的工位文件。swapWith：这台相机原来是哪个工位的，和它对调。
export function withCamera(
    content: unknown,
    station: string,
    ref: CameraRef,
    { swapWith, dropFeatures }: { swapWith: string | null; dropFeatures: boolean },
): unknown {
    const next = structuredClone(content);
    const camera = cameraOf(next, station);
    const old = cameraRefOf(next, station);
    if (camera === null) return next;
    const other = swapWith === null ? null : cameraOf(next, swapWith);
    if (other !== null && old !== null) setCamera(other, old);
    setCamera(camera, ref);
    if (dropFeatures) {
        const features = featuresOf(camera).filter((f) => isTriggerFeature(f.name));
        if (features.length > 0) camera.features = features;
        else delete camera.features;
    }
    return next;
}
