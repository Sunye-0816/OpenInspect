// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 给工位配相机（任务 038、040、043）：存在工位文件里相机的 driver 和 id，曝光、触发这些参数留着；几台相机时 input 是
// 相机名，也是流程里图像输入的名字。

import type { CameraDevice } from "./api/types";
import { captureOf, isTriggerFeature } from "./captureMode";
import {
    cameraOf,
    camerasOf,
    inputOf,
    isRecord,
    type Fields,
    featuresOf,
    stationsOf,
} from "./stationCamera";

export const MAX_CAMERAS = 8;

// 取图的两种方式：直连网口、USB3 相机，或者通过相机厂商自带的 GenTL 驱动（任务 043）。
const DIRECT = "acquire.aravis";
export const GENTL = "acquire.gentl";

export interface CameraRef {
    driver: string;
    id: string; // 相机的编号，网口相机也可以是 IP
}

// 查找相机时列出来的一台。
export interface FoundCamera extends CameraDevice {
    driver: string;
}

// 工位的第 index 台相机。没有这一台、字段不对时为 null。
export function cameraRefOf(content: unknown, station: string, index = 0): CameraRef | null {
    const camera = cameraOf(content, station, index);
    if (typeof camera?.driver !== "string" || typeof camera.id !== "string") return null;
    return { driver: camera.driver, id: camera.id };
}

// 工位文件里写的是不是这一台：网口相机可能写的是 IP。
export function isCamera(ref: CameraRef, found: FoundCamera): boolean {
    if (ref.driver !== found.driver) return false;
    return ref.id === found.id || (found.address !== "" && ref.id === found.address);
}

// 两处写的是不是同一台：一处写编号、一处写 IP 时，要靠查到的相机才认得出来。同一台相机直连查得到，厂商驱动也查得到，
// 两边的编号一样；厂商名写得不一样时看型号和序列号。
export function isSameCamera(a: CameraRef, b: CameraRef, found: readonly FoundCamera[]): boolean {
    if (a.driver === b.driver && a.id === b.id) return true;
    if (found.some((f) => isCamera(a, f) && isCamera(b, f))) return true;
    if (a.driver === b.driver || (a.driver !== GENTL && b.driver !== GENTL)) return false;
    const [one, other] = [a, b].map((ref) => found.find((f) => isCamera(ref, f)));
    if ((one?.id ?? a.id) === (other?.id ?? b.id)) return true;
    return (
        one !== undefined &&
        one.model === other?.model &&
        one.serial === other.serial &&
        /[1-9a-z]/i.test(one.serial) // 没有序列号的相机有的写一串 0
    );
}

// 一共几台：直连和厂商驱动都查得到的算一台。
export function countCameras(found: readonly FoundCamera[]): number {
    return found.filter((c, i) => !found.slice(0, i).some((d) => isSameCamera(c, d, found))).length;
}

// 手写的编号或者 IP 用哪个驱动打开：查到过的用查到它的那个；厂商驱动不认 IP，IP 都是直连。
export function typedCamera(
    text: string,
    saved: CameraRef | null,
    found: readonly FoundCamera[],
): CameraRef {
    const known = found.filter((f) => isCamera({ driver: f.driver, id: text }, f));
    const usual = saved?.driver ?? found[0]?.driver ?? DIRECT;
    const typed = /^\d+(\.\d+){3}$/.test(text) && usual === GENTL ? DIRECT : usual;
    const driver = known.some((f) => f.driver === typed) ? typed : (known[0]?.driver ?? typed);
    return { driver, id: text };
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
        if (cameraIndex(content, id, camera, found) >= 0) return id;
    }
    return null;
}

// 工位文件里写给现在这台相机的参数，例如 ExposureTime。什么时候拍的不算，那是在“拍照方式”里设的。
export function cameraFeatures(content: unknown, station: string, index = 0): string[] {
    const camera = cameraOf(content, station, index);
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
    {
        swapWith,
        dropFeatures,
        index = 0,
        found = [],
    }: {
        swapWith: string | null;
        dropFeatures: boolean;
        index?: number;
        found?: readonly FoundCamera[];
    },
): unknown {
    const next = structuredClone(content);
    const camera = cameraOf(next, station, index);
    const old = cameraRefOf(next, station, index);
    if (camera === null) return next;
    const other =
        swapWith === null
            ? null
            : cameraOf(
                  next,
                  swapWith,
                  camerasOf(next, swapWith).length === 1
                      ? 0
                      : cameraIndex(next, swapWith, ref, found),
              );
    if (other !== null && old !== null) setCamera(other, old);
    setCamera(camera, ref);
    if (dropFeatures) {
        const features = featuresOf(camera).filter((f) => isTriggerFeature(f.name));
        if (features.length > 0) camera.features = features;
        else delete camera.features;
    }
    return next;
}

// 相机 ref 是工位的第几台，没在用时为 -1。
export function cameraIndex(
    content: unknown,
    station: string,
    ref: CameraRef,
    found: readonly FoundCamera[],
) {
    return camerasOf(content, station).findIndex((_, index) => {
        const old = cameraRefOf(content, station, index);
        return old !== null && isSameCamera(old, ref, found);
    });
}

// 第 index 台叫 name 哪里不对，没问题时为空。规则和服务检查工位文件时一样。
export function inputProblem(list: Fields[], index: number, name: string) {
    if (!/^[a-zA-Z_]\w*$/.test(name)) return "相机名只能用字母、数字和下划线，不能以数字开头。";
    if (list.some((c, i) => i !== index && inputOf(c).toLowerCase() === name.toLowerCase()))
        return "相机名重复，大小写不同也算同名。";
    return "";
}

// 一台相机的工位加第二台时，要不要改成定时拍照：连续出图的、认不出拍照方式的凑不成一件。
export function needsTimer(content: unknown, station: string) {
    const list = camerasOf(content, station);
    const mode = captureOf(content, station)?.mode;
    return (
        list.length === 1 &&
        !Number(list[0]?.software_trigger_interval_ms) &&
        (mode === "free" || mode === undefined)
    );
}

// takeFrom：新加的相机原来是哪个工位的，那个工位从工位文件里去掉。
type Change =
    | { kind: "add"; ref: CameraRef; takeFrom: string | null }
    | { kind: "remove" }
    | { kind: "edit"; primary: boolean };

// 加、删、改第 index 台相机以后的工位文件，name 是它的名字。只改工位文件，不动流程文件；换成哪台相机由 withCamera 改。
export function changeCameras(
    content: unknown,
    station: string,
    index: number,
    name: string,
    change: Change,
) {
    const next = structuredClone(content);
    const list = camerasOf(next, station);
    const target = stationsOf(next).find((s) => s.id === station);
    if (!target || !isRecord(next) || !list.length) return next;
    const first = list[0]!;
    if (change.kind === "add") {
        if (list.length >= MAX_CAMERAS || inputProblem(list, list.length, name)) return next;
        if (change.takeFrom)
            next.stations = stationsOf(next).filter((s) => s.id !== change.takeFrom);
        if (needsTimer(content, station)) {
            first.software_trigger_interval_ms = 1000;
            const keep = featuresOf(first).filter((f) => !isTriggerFeature(f.name));
            if (keep.length) first.features = keep;
            else delete first.features;
        }
        const added: Fields = { ...change.ref, input: name };
        for (const key of ["trigger", "software_trigger_interval_ms", "buffer_count"])
            if (first[key] !== undefined) added[key] = first[key];
        const triggers = featuresOf(first).filter((f) => isTriggerFeature(f.name));
        if (triggers.length) added.features = triggers;
        list.push(added);
    } else if (change.kind === "remove") {
        if (list.length === 1 || !list[index]) return next;
        list.splice(index, 1);
        if (list.length === 1) {
            delete target.pair_window_ms;
            const remaining = list[0]!;
            // 单相机定时触发需要驱动参数。由多台退回单台时还原连续出图。
            if (Number(remaining.software_trigger_interval_ms) > 0) {
                delete remaining.software_trigger_interval_ms;
                remaining.features = [
                    { name: "TriggerMode", value: "Off" },
                    ...featuresOf(remaining).filter((f) => !isTriggerFeature(f.name)),
                ];
            }
        }
    } else {
        const camera = list[index];
        if (!camera || inputProblem(list, index, name)) return next;
        if (name !== inputOf(camera)) camera.input = name;
        if (change.primary) {
            list.splice(index, 1);
            list.unshift(camera);
        }
    }
    target.cameras = list;
    if (change.kind !== "edit")
        next.version = stationsOf(next).some(
            (s) => Array.isArray(s.cameras) && s.cameras.length > 1,
        )
            ? 2
            : 1;
    return next;
}
