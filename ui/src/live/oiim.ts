// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 图像的二进制格式（docs/api/service-api.md 第 5 节），多字节的数都是小端：
//   "OIIM" | uint32 头 JSON 的字节数 N | 头 JSON（空格补齐，使 8+N 是 8 的倍数）| 像素
// 像素逐行紧排，彩色按 B、G、R。这里只做解析和换成画布用的 RGBA，不碰 DOM，Worker 和单元测试都能用。

export type SampleDepth = "u8" | "u16" | "f32";
export type ImageKind = "preview" | "image" | "region";

// 样图的图（接口文档 3.12）头里没有 station、seq、frame_id，换成 sample（样图编号）：解出来 station 为空字符串，
// seq、frame_id 为 0。别的图没有 sample。
// 调曝光拍的图（3.31）也没有 seq、frame_id，解出来为 0，换成 tune。
export interface ImageHeader {
    type: ImageKind;
    station: string;
    input?: string;
    seq: number;
    frame_id: number;
    sample?: number;
    record?: number;
    tune?: TuneShotInfo;
    x: number;
    y: number;
    width: number;
    height: number;
    channels: 1 | 3;
    depth: SampleDepth;
    source_width: number;
    source_height: number;
}

// 拍完时相机里的曝光、增益（相机没有这一项时为 null），原图的平均亮度和过曝的像素占多少（0~1）。
export interface TuneShotInfo {
    exposure: number | null;
    gain: number | null;
    mean: number;
    saturated: number;
}

export interface DecodedImage {
    header: ImageHeader;
    pixels: Uint8Array | Uint16Array | Float32Array;
}

export class ImageFormatError extends Error {
    constructor(message: string) {
        super(message);
        this.name = "ImageFormatError";
    }
}

const MAGIC = [0x4f, 0x49, 0x49, 0x4d]; // "OIIM"
const MAX_HEADER_BYTES = 64 * 1024; // 头 JSON 只有十几个字段，再大就是坏数据
const MAX_SIDE = 65535;

function isCount(v: unknown, min: number): v is number {
    return typeof v === "number" && Number.isSafeInteger(v) && v >= min;
}

function isTuneShotInfo(v: unknown): v is TuneShotInfo {
    if (typeof v !== "object" || v === null) return false;
    const t = v as Record<string, unknown>;
    const number = (x: unknown) => typeof x === "number";
    return (
        [t.exposure, t.gain].every((x) => x === null || number(x)) &&
        number(t.mean) &&
        number(t.saturated)
    );
}

function parseHeader(json: unknown): ImageHeader {
    if (typeof json !== "object" || json === null || Array.isArray(json)) {
        throw new ImageFormatError("image header is not a JSON object");
    }
    const h = json as Record<string, unknown>;
    const kind = h.type;
    if (kind !== "preview" && kind !== "image" && kind !== "region") {
        throw new ImageFormatError(`unknown image type ${String(kind)}`);
    }
    if (
        h.record !== undefined &&
        (kind === "preview" || h.sample !== undefined || !isCount(h.record, 1))
    )
        throw new ImageFormatError("bad record in the image header");
    if (h.sample !== undefined) {
        if (kind === "preview" || !isCount(h.sample, 1)) {
            throw new ImageFormatError("bad sample in the image header");
        }
        h.station = "";
        h.seq = 0;
        h.frame_id = 0;
    }
    if (h.input !== undefined && typeof h.input !== "string")
        throw new ImageFormatError("invalid camera input");
    if (h.tune !== undefined) {
        if (kind !== "image" || !isTuneShotInfo(h.tune)) {
            throw new ImageFormatError("bad tune in the image header");
        }
        h.seq = 0;
        h.frame_id = 0;
    }
    if (typeof h.station !== "string") throw new ImageFormatError("image header has no station");
    for (const key of ["seq", "frame_id", "x", "y"]) {
        if (!isCount(h[key], 0)) throw new ImageFormatError(`bad ${key} in the image header`);
    }
    for (const key of ["width", "height"]) {
        const v = h[key];
        if (!isCount(v, 1) || v > MAX_SIDE)
            throw new ImageFormatError(`bad ${key} in the image header`);
    }
    for (const key of ["source_width", "source_height"]) {
        if (!isCount(h[key], 1)) throw new ImageFormatError(`bad ${key} in the image header`);
    }
    if (h.channels !== 1 && h.channels !== 3) {
        throw new ImageFormatError(`unsupported channel count ${String(h.channels)}`);
    }
    if (h.depth !== "u8" && h.depth !== "u16" && h.depth !== "f32") {
        throw new ImageFormatError(`unsupported sample depth ${String(h.depth)}`);
    }
    return h as unknown as ImageHeader;
}

// 缩小图相对原图的整数缩小倍数 k（docs/api/service-api.md 第 5 节）。
// 服务端取最小整数 k 使 ⌈max(sw, sh) / k⌉ ≤ max_side，客户端按 ⌈max(sw, sh) / max(w, h)⌉ 算回 k；
// region 类型原样裁图，缩小倍数为 1。
export function downscaleFactor(
    header: Pick<ImageHeader, "type" | "width" | "height" | "source_width" | "source_height">,
): number {
    if (header.type === "region") return 1;
    const srcLong = Math.max(header.source_width, header.source_height);
    const dstLong = Math.max(header.width, header.height);
    if (srcLong <= 0 || dstLong <= 0) return 1;
    return Math.max(1, Math.ceil(srcLong / dstLong));
}

export function decodeImage(buffer: ArrayBuffer): DecodedImage {
    const bytes = new Uint8Array(buffer);
    if (bytes.length < 8 || MAGIC.some((m, i) => bytes[i] !== m)) {
        throw new ImageFormatError("not an OIIM image");
    }
    const headerBytes = new DataView(buffer).getUint32(4, true);
    const start = 8 + headerBytes;
    if (headerBytes > MAX_HEADER_BYTES || start > bytes.length) {
        throw new ImageFormatError(`bad image header length ${headerBytes}`);
    }
    if (start % 8 !== 0) throw new ImageFormatError("image pixels do not start at a multiple of 8");
    let json: unknown;
    try {
        json = JSON.parse(
            new TextDecoder("utf-8", { fatal: true }).decode(bytes.subarray(8, start)),
        );
    } catch {
        throw new ImageFormatError("image header is not valid JSON");
    }
    const header = parseHeader(json);
    const samples = header.width * header.height * header.channels;
    const sampleBytes = header.depth === "u8" ? 1 : header.depth === "u16" ? 2 : 4;
    if (bytes.length - start !== samples * sampleBytes) {
        throw new ImageFormatError(
            `image has ${bytes.length - start} pixel bytes, expected ${samples * sampleBytes}`,
        );
    }
    const pixels =
        header.depth === "u8"
            ? new Uint8Array(buffer, start, samples)
            : header.depth === "u16"
              ? new Uint16Array(buffer, start, samples)
              : new Float32Array(buffer, start, samples);
    return { header, pixels };
}

// 一个样本换成 0~255：u16 取高 8 位，f32 把 0~1 映射到 0~255（超出的截断，NaN 当 0）。
function to8(v: number, depth: SampleDepth): number {
    if (depth === "u8") return v;
    if (depth === "u16") return v >> 8;
    return v > 0 ? Math.min(255, Math.round(v * 255)) : 0;
}

// 换成画布用的 RGBA（每像素 4 字节，A 为 255）。预览图总是 u8，单独走快的路径：
// 按 32 位一次写一个像素（浏览器都是小端，内存里依次是 R、G、B、A）。
export function toRgba(image: DecodedImage): Uint8ClampedArray<ArrayBuffer> {
    const { width, height, channels, depth } = image.header;
    const count = width * height;
    const out = new Uint8ClampedArray(count * 4);
    const px = new Uint32Array(out.buffer);
    const src = image.pixels;
    if (depth === "u8" && channels === 1) {
        for (let i = 0; i < count; i++) {
            const v = src[i]!;
            px[i] = 0xff000000 | (v << 16) | (v << 8) | v;
        }
    } else if (depth === "u8") {
        for (let i = 0, k = 0; i < count; i++, k += 3) {
            px[i] = 0xff000000 | (src[k]! << 16) | (src[k + 1]! << 8) | src[k + 2]!;
        }
    } else {
        for (let i = 0, k = 0; i < count; i++, k += channels) {
            const b = to8(src[k]!, depth);
            const g = channels === 3 ? to8(src[k + 1]!, depth) : b;
            const r = channels === 3 ? to8(src[k + 2]!, depth) : b;
            px[i] = 0xff000000 | (b << 16) | (g << 8) | r;
        }
    }
    return out;
}
