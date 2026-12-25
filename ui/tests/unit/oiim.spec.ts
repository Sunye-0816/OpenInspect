// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 二进制图像（接口文档第 5 节）的解码和换 RGBA。

import { expect, test } from "@playwright/test";
import { decodeImage, downscaleFactor, ImageFormatError, toRgba } from "../../src/live/oiim";

type Header = Record<string, unknown>;

function header(overrides: Header = {}): Header {
    return {
        type: "preview",
        station: "top",
        seq: 7,
        frame_id: 42,
        x: 0,
        y: 0,
        width: 2,
        height: 2,
        channels: 1,
        depth: "u8",
        source_width: 8,
        source_height: 8,
        ...overrides,
    };
}

// 按格式拼一条消息。h 是字符串时原样当头；pad 为 false 时故意让像素不从 8 的倍数开始。
function encode(h: Header | string, pixels: ArrayBufferView, pad = true): ArrayBuffer {
    let json = typeof h === "string" ? h : JSON.stringify(h);
    if (pad) json += " ".repeat((8 - ((8 + json.length) % 8)) % 8);
    else if ((8 + json.length) % 8 === 0) json += " ";
    const head = new TextEncoder().encode(json);
    const out = new Uint8Array(8 + head.length + pixels.byteLength);
    out.set([0x4f, 0x49, 0x49, 0x4d]);
    new DataView(out.buffer).setUint32(4, head.length, true);
    out.set(head, 8);
    out.set(new Uint8Array(pixels.buffer, pixels.byteOffset, pixels.byteLength), 8 + head.length);
    return out.buffer;
}

function rgba(buffer: ArrayBuffer): number[] {
    return Array.from(toRgba(decodeImage(buffer)));
}

test("灰度 u8：头的字段原样给出，换成 RGBA 时三个通道一样", () => {
    const buffer = encode(header(), new Uint8Array([0, 10, 200, 255]));
    const image = decodeImage(buffer);
    expect(image.header).toMatchObject({
        station: "top",
        seq: 7,
        frame_id: 42,
        width: 2,
        height: 2,
    });
    expect(image.header.source_width).toBe(8);
    expect(rgba(buffer)).toEqual([
        0, 0, 0, 255, 10, 10, 10, 255, 200, 200, 200, 255, 255, 255, 255, 255,
    ]);
});

test("彩色按 B、G、R 排，换成 R、G、B、A", () => {
    const buffer = encode(
        header({ width: 2, height: 1, channels: 3 }),
        new Uint8Array([1, 2, 3, 40, 50, 60]),
    );
    expect(rgba(buffer)).toEqual([3, 2, 1, 255, 60, 50, 40, 255]);
});

test("u16 取高 8 位，f32 把 0~1 映射到 0~255，超出的截断，NaN 当 0", () => {
    const u16 = encode(
        header({ type: "region", width: 3, height: 1, depth: "u16" }),
        new Uint16Array([0x0100, 0xff00, 0x7fff]),
    );
    expect(rgba(u16).filter((_, i) => i % 4 === 0)).toEqual([1, 255, 127]);
    const f32 = encode(
        header({ type: "region", width: 4, height: 1, depth: "f32" }),
        new Float32Array([0.5, 2, -1, Number.NaN]),
    );
    expect(rgba(f32).filter((_, i) => i % 4 === 0)).toEqual([128, 255, 0, 0]);
});

test("像素从 8 的倍数开始，可以直接建 Uint16Array", () => {
    const buffer = encode(
        header({ type: "region", width: 1, height: 1, depth: "u16" }),
        new Uint16Array([0x1234]),
    );
    const image = decodeImage(buffer);
    expect(image.pixels).toBeInstanceOf(Uint16Array);
    expect(image.pixels[0]).toBe(0x1234);
});

test("样图的图：头里没有工位、序号，换成样图编号", () => {
    const h = header({ type: "image", sample: 3 });
    delete h.station;
    delete h.seq;
    delete h.frame_id;
    const image = decodeImage(encode(h, new Uint8Array(4)));
    expect(image.header.sample).toBe(3);
    expect(image.header.station).toBe("");
    expect(image.header.seq).toBe(0);
    expect(image.header.frame_id).toBe(0);
    expect(decodeImage(encode(header(), new Uint8Array(4))).header.sample).toBeUndefined();
});

test("坏数据报 ImageFormatError", () => {
    const good = encode(header(), new Uint8Array(4));
    const bad: [string, ArrayBuffer][] = [
        ["太短", new ArrayBuffer(6)],
        [
            "魔数不对",
            (() => {
                const b = good.slice(0);
                new Uint8Array(b)[0] = 0x58;
                return b;
            })(),
        ],
        [
            "头长超出消息",
            (() => {
                const b = good.slice(0);
                new DataView(b).setUint32(4, 1_000_000, true);
                return b;
            })(),
        ],
        ["没补齐到 8 的倍数", encode(header({ station: "t" }), new Uint8Array(4), false)],
        ["头不是 JSON", encode("not json", new Uint8Array(4))],
        ["通道数不对", encode(header({ channels: 2 }), new Uint8Array(8))],
        ["位深不认识", encode(header({ depth: "u32" }), new Uint8Array(16))],
        ["宽为 0", encode(header({ width: 0 }), new Uint8Array(0))],
        ["seq 是负数", encode(header({ seq: -1 }), new Uint8Array(4))],
        ["样图编号是 0", encode(header({ type: "image", sample: 0 }), new Uint8Array(4))],
        ["预览图带样图编号", encode(header({ sample: 1 }), new Uint8Array(4))],
        ["像素少一个字节", encode(header(), new Uint8Array(3))],
        ["像素多一个字节", encode(header(), new Uint8Array(5))],
    ];
    for (const [name, buffer] of bad) {
        expect(() => decodeImage(buffer), name).toThrow(ImageFormatError);
    }
    expect(
        () => decodeImage(encode(header({ width: 65536, height: 1 }), new Uint8Array(65536))),
        "像素宽超过 65535",
    ).toThrow(ImageFormatError);
});

test("15：原图边长超过 65535 的缩小图可以正常解码", () => {
    const wide = decodeImage(
        encode(
            header({
                type: "image",
                sample: 1,
                width: 1015,
                height: 1,
                source_width: 70000,
                source_height: 64,
            }),
            new Uint8Array(1015),
        ),
    );
    expect(wide.header.source_width).toBe(70000);
    expect(wide.header.width).toBe(1015);

    const tall = decodeImage(
        encode(
            header({
                type: "image",
                sample: 2,
                width: 1,
                height: 1015,
                source_width: 64,
                source_height: 70000,
            }),
            new Uint8Array(1015),
        ),
    );
    expect(tall.header.source_height).toBe(70000);
});

test("10：downscaleFactor 算回服务的整数缩小倍数 k，和 ⌈长边/k⌉ ≤ max_side 一致", () => {
    const serverK = (sw: number, sh: number, maxSide: number) => {
        const long = Math.max(sw, sh);
        let k = 1;
        while (Math.ceil(long / k) > maxSide) k++;
        return k;
    };
    const cases: [number, number, number, number][] = [
        [640, 480, 1024, 1],
        [2048, 1024, 1024, 2],
        [8191, 8, 4096, 2],
        [4097, 128, 4096, 2],
        [70000, 1000, 1024, 69],
        [1000, 70000, 4096, 18],
    ];
    for (const [sw, sh, maxSide, expected] of cases) {
        const k = serverK(sw, sh, maxSide);
        expect(k, `${sw}x${sh}@${maxSide}`).toBe(expected);
        const w = Math.ceil(sw / k);
        const h = Math.ceil(sh / k);
        expect(
            downscaleFactor({
                type: "image",
                width: w,
                height: h,
                source_width: sw,
                source_height: sh,
            }),
            `${sw}x${sh}->${w}x${h}`,
        ).toBe(k);
    }
    expect(
        downscaleFactor({
            type: "region",
            width: 100,
            height: 100,
            source_width: 8191,
            source_height: 1000,
        }),
    ).toBe(1);
});

test("调曝光拍的图：没有 seq、frame_id，带着曝光、增益和亮度", () => {
    const { seq: _, frame_id: __, ...rest } = header({ type: "image" });
    const tune = { exposure: 5000, gain: null, mean: 0.4, saturated: 0 };
    const pixels = new Uint8Array(4);
    expect(decodeImage(encode({ ...rest, tune }, pixels)).header).toMatchObject({
        station: "top",
        seq: 0,
        frame_id: 0,
        tune,
    });
    const bad = [
        { ...rest, tune: { ...tune, exposure: "5000" } },
        { ...rest, tune: { exposure: 1, gain: 1, mean: 1 } },
        { ...rest, tune: null },
        { ...rest, type: "preview", tune },
    ];
    for (const h of bad) expect(() => decodeImage(encode(h, pixels))).toThrow(ImageFormatError);
});
