// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 给工位换相机时工位文件怎么改。

import { expect, test } from "@playwright/test";
import {
    cameraFeatures,
    changeCameras,
    countCameras,
    inputProblem,
    cameraRefOf,
    type FoundCamera,
    isCamera,
    isSameCamera,
    otherStationUsing,
    typedCamera,
    withCamera,
} from "../../src/cameraChoice";

import { cameraOf, camerasOf, stationsOf } from "../../src/stationCamera";
const ARAVIS = "acquire.aravis";
const GENTL = "acquire.gentl";

const list = (features: Record<string, string>) =>
    Object.entries(features).map(([name, value]) => ({ name, value }));

function file(top: Record<string, unknown> = {}) {
    return {
        format: "openinspect.station",
        version: 1,
        name: "一号线",
        stations: [
            { id: "side", flow: "side.json", cameras: [{ driver: ARAVIS, id: "192.168.1.20" }] },
            {
                id: "top",
                flow: "top.json",
                cameras: [{ input: "image", driver: ARAVIS, id: "Fake_1", ...top }],
                grab_timeout_ms: 2000,
            },
        ],
    };
}

function found(id: string, address = "", driver = ARAVIS): FoundCamera {
    return {
        driver,
        id,
        vendor: "",
        model: "",
        serial: "",
        transport: address === "" ? "usb3" : "gige",
        address,
        problem: null,
    };
}

const ref = (id: string, driver = ARAVIS) => ({ driver, id });
const KEEP = { swapWith: null, dropFeatures: false };

test("现在用的是哪台；内容不对时是 null", () => {
    expect(cameraRefOf(file(), "top")).toEqual(ref("Fake_1"));
    expect(cameraRefOf(file(), "none")).toBeNull();
    expect(cameraRefOf(file({ id: 7 }), "top")).toBeNull();
    for (const bad of [null, {}, { stations: [null, { id: "top" }, { id: "top", cameras: {} }] }]) {
        expect(cameraRefOf(bad, "top")).toBeNull();
        expect(withCamera(bad, "top", ref("A"), KEEP)).toEqual(bad);
    }
});

test("写 IP 的和写编号的认得出是同一台", () => {
    const gige = found("Basler-1", "192.168.1.20");
    expect(isCamera(ref("Basler-1"), gige)).toBe(true);
    expect(isCamera(ref("192.168.1.20"), gige)).toBe(true);
    expect(isCamera(ref("Basler-1", "acquire.other"), gige)).toBe(false);
    expect(isCamera(ref(""), found("Hik-1"))).toBe(false); // USB3 相机没有 IP
    expect(isSameCamera(ref("Basler-1"), ref("192.168.1.20"), [gige])).toBe(true);
    expect(isSameCamera(ref("Basler-1"), ref("192.168.1.20"), [])).toBe(false);
    expect(isSameCamera(ref("x"), ref("x"), [])).toBe(true);
    expect(otherStationUsing(file(), "top", ref("Basler-1"), [gige])).toBe("side");
    expect(otherStationUsing(file(), "side", ref("Basler-1"), [gige])).toBeNull();
    expect(otherStationUsing(file(), "top", ref("Hik-1"), [gige])).toBeNull();
});

test("直连和厂商驱动查到的认得出是同一台", () => {
    const direct = { ...found("Basler-1", "192.168.1.20"), model: "acA", serial: "240" };
    const vendor = { ...found("Basler-1", "", GENTL), model: "acA", serial: "240" };
    const both = [direct, vendor];
    // 编号一样；一边写的是 IP；没查到时只看编号
    expect(isSameCamera(ref("Basler-1"), ref("Basler-1", GENTL), both)).toBe(true);
    expect(isSameCamera(ref("192.168.1.20"), ref("Basler-1", GENTL), both)).toBe(true);
    expect(isSameCamera(ref("Basler-1", GENTL), ref("Basler-1"), [])).toBe(true);
    expect(isSameCamera(ref("Basler-1", GENTL), ref("Basler-2"), both)).toBe(false);
    expect(isSameCamera(ref("1", "acquire.a"), ref("1", "acquire.b"), [])).toBe(false);
    expect(otherStationUsing(file(), "top", ref("Basler-1", GENTL), both)).toBe("side");
    expect(countCameras([...both, found("Hik-1")])).toBe(2);

    // 厂商名写得不一样时看型号和序列号，序列号是一串 0 的不算
    const renamed = { ...vendor, id: "Basler AG-1" };
    expect(isSameCamera(ref("Basler-1"), ref("Basler AG-1", GENTL), [direct, renamed])).toBe(true);
    const zero = { serial: "000" };
    expect(countCameras([direct, renamed])).toBe(1);
    expect(
        countCameras([
            { ...direct, ...zero },
            { ...renamed, ...zero },
        ]),
    ).toBe(2);

    // 和别的工位对调时，两边的驱动跟着相机走
    const next = withCamera(file(), "top", ref("Basler-1", GENTL), {
        ...KEEP,
        swapWith: "side",
        found: both,
    });
    expect(cameraRefOf(next, "top")).toEqual(ref("Basler-1", GENTL));
    expect(cameraRefOf(next, "side")).toEqual(ref("Fake_1"));
});

test("手写的编号或者 IP 用哪个驱动", () => {
    const direct = found("Basler-1", "192.168.1.20");
    const vendor = found("Hik-1", "", GENTL);
    const both = [direct, vendor];
    expect(typedCamera("10.0.0.5", null, [])).toEqual(ref("10.0.0.5"));
    expect(typedCamera("10.0.0.5", ref("Hik-1", GENTL), both)).toEqual(ref("10.0.0.5"));
    expect(typedCamera("Hik-2", ref("Hik-1", GENTL), both)).toEqual(ref("Hik-2", GENTL));
    expect(typedCamera("Hik-2", ref("Basler-1"), both)).toEqual(ref("Hik-2"));
    // 查到过的用查到它的那个；两个都查到时用现在的
    expect(typedCamera("Hik-1", ref("Basler-1"), both)).toEqual(ref("Hik-1", GENTL));
    const twice = [direct, { ...direct, driver: GENTL, address: "" }];
    expect(typedCamera("Basler-1", ref("x"), twice)).toEqual(ref("Basler-1"));
    expect(typedCamera("Basler-1", ref("x", GENTL), twice)).toEqual(ref("Basler-1", GENTL));
});

test("只换 driver 和 id，别的都不动，原来的内容不改", () => {
    const features = list({ ExposureTime: "5000", TriggerMode: "On" });
    const content = file({ features, buffer_count: 8, options: { a: "b" } });
    const before = structuredClone(content);
    const next = withCamera(content, "top", ref("Hik-1"), KEEP);
    expect(content).toEqual(before);
    expect(next).toEqual(file({ id: "Hik-1", features, buffer_count: 8, options: { a: "b" } }));
    // 换了驱动，驱动自己的选项去掉。
    expect(withCamera(content, "top", ref("Hik-1", "acquire.other"), KEEP)).toEqual(
        file({ driver: "acquire.other", id: "Hik-1", features, buffer_count: 8 }),
    );
});

test("去掉写给原来相机的参数，什么时候拍的留着", () => {
    const content = file({
        features: list({ Width: "640", TriggerMode: "On", TriggerSource: "Line1", Gain: "3" }),
    });
    expect(cameraFeatures(content, "top")).toEqual(["Width", "Gain"]);
    expect(cameraFeatures(content, "side")).toEqual([]);
    const drop = { swapWith: null, dropFeatures: true };
    expect(withCamera(content, "top", ref("Hik-1"), drop)).toEqual(
        file({ id: "Hik-1", features: list({ TriggerMode: "On", TriggerSource: "Line1" }) }),
    );
    const plain = file({ features: list({ Width: "640" }) });
    expect(withCamera(plain, "top", ref("Hik-1"), drop)).toEqual(file({ id: "Hik-1" }));
});

test("选别的工位的相机时两个工位对调", () => {
    const next = withCamera(file(), "top", ref("Basler-1"), { ...KEEP, swapWith: "side" });
    expect(cameraRefOf(next, "top")).toEqual(ref("Basler-1"));
    expect(cameraRefOf(next, "side")).toEqual(ref("Fake_1"));
});

test("第二台也查重、按设备交换，能改名和重排主相机", () => {
    const orig = file({ trigger: "command", features: list({ Width: "800" }) });
    const added = changeCameras(orig, "top", 1, "side", {
        kind: "add",
        ref: ref("B"),
        takeFrom: null,
    });
    expect(added).toMatchObject({ version: 2 });
    expect(cameraOf(added, "top", 1)).toEqual({ ...ref("B"), input: "side", trigger: "command" });
    expect(otherStationUsing(added, "side", ref("B"), [])).toBe("top");
    const swapped = withCamera(added, "side", ref("B"), { ...KEEP, swapWith: "top" });
    expect(cameraRefOf(swapped, "top", 1)).toEqual(ref("192.168.1.20"));
    expect(cameraRefOf(swapped, "top")).toEqual(ref("Fake_1"));
    const moved = changeCameras(added, "top", 1, "rim", { kind: "edit", primary: true });
    expect(cameraOf(moved, "top")).toMatchObject({ id: "B", input: "rim" });
    expect(inputProblem(camerasOf(moved, "top"), 1, "RIM")).toContain("重复");
    expect(inputProblem([], 0, "3a")).not.toBe("");
    expect(inputProblem([], 0, "_top2")).toBe("");
});

test("多台变一台后去掉配对窗口，按整个文件选版本", () => {
    const pair = { kind: "add" as const, ref: ref("B"), takeFrom: null };
    const top = changeCameras(file(), "top", 1, "b", pair);
    const both = changeCameras(top, "side", 1, "c", { ...pair, ref: ref("C") });
    stationsOf(both)[1]!.pair_window_ms = 100;
    const one = changeCameras(both, "top", 0, "", { kind: "remove" });
    expect(one).toMatchObject({ version: 2 });
    expect(stationsOf(one)[1]).not.toHaveProperty("pair_window_ms");
    expect(changeCameras(one, "side", 1, "", { kind: "remove" })).toMatchObject({ version: 1 });
});
