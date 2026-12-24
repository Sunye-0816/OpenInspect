// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 给工位换相机时工位文件怎么改。

import { expect, test } from "@playwright/test";
import {
    cameraFeatures,
    cameraRefOf,
    type FoundCamera,
    isCamera,
    isSameCamera,
    otherStationUsing,
    withCamera,
} from "../../src/cameraChoice";

const ARAVIS = "acquire.aravis";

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
