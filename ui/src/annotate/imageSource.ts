// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 取数据集里的图，解开给画布用。照片带方向信息（EXIF）的由浏览器转正；PGM、PPM 浏览器不认，自己解。留着最近
// 几张，翻到提前取好的下一张不用等。

import { api } from "../api/client";

export class BadImageError extends Error {}

// 二进制的 PGM（P5）、PPM（P6）；16 位的按最大值换成 8 位看。
export function decodePnm(bytes: Uint8Array): {
    width: number;
    height: number;
    rgba: Uint8ClampedArray<ArrayBuffer>;
} {
    const bad = () => new BadImageError("PGM、PPM 只认二进制的（P5、P6），或者文件坏了");
    let at = 2;
    const number = () => {
        // 空白和 # 开头的注释分开几个数。
        for (; at < bytes.length; at++) {
            if (bytes[at] === 0x23) while (at < bytes.length && bytes[at] !== 0x0a) at++;
            else if (bytes[at]! > 0x20) break;
        }
        let value = 0;
        for (; bytes[at]! >= 0x30 && bytes[at]! <= 0x39; at++)
            value = value * 10 + bytes[at]! - 0x30;
        return value;
    };
    const channels = bytes[1] === 0x35 ? 1 : 3;
    if (bytes[0] !== 0x50 || (bytes[1] !== 0x35 && bytes[1] !== 0x36)) throw bad();
    const [width, height, max] = [number(), number(), number()];
    at++; // 后面正好一个空白
    const step = max > 255 ? 2 : 1;
    const samples = width * height * channels;
    if (!(samples > 0) || max < 1 || max > 65535 || bytes.length - at < samples * step) throw bad();
    const rgba = new Uint8ClampedArray(width * height * 4).fill(255);
    for (let i = 0; i < samples; i++) {
        const p = at + i * step;
        const value = ((step === 2 ? bytes[p]! * 256 + bytes[p + 1]! : bytes[p]!) * 255) / max;
        if (channels === 1) rgba.fill(value, i * 4, i * 4 + 3);
        else rgba[Math.floor(i / 3) * 4 + (i % 3)] = value;
    }
    return { width, height, rgba };
}

async function fetchImage(dataset: string, path: string): Promise<ImageBitmap> {
    const blob = await api.datasetFile(dataset, path);
    if (/\.p[gp]m$/i.test(path)) {
        const { width, height, rgba } = decodePnm(new Uint8Array(await blob.arrayBuffer()));
        return createImageBitmap(new ImageData(rgba, width, height));
    }
    try {
        return await createImageBitmap(blob);
    } catch {
        throw new BadImageError("这张图打不开，可能只传了一半，或者格式不对");
    }
}

export class ImageSource {
    private readonly fetch: (path: string) => Promise<ImageBitmap>;
    private readonly keep: number;
    // 最近用的在后。
    private readonly images = new Map<string, Promise<ImageBitmap>>();
    private shown: string | null = null; // 正看着的

    constructor(
        dataset: string,
        keep = 4,
        fetch = (path: string): Promise<ImageBitmap> => fetchImage(dataset, path),
    ) {
        this.keep = keep;
        this.fetch = fetch;
    }

    // 现在要看的。
    get(path: string): Promise<ImageBitmap> {
        this.shown = path;
        return this.take(path);
    }

    // 等一下可能要看的，先取好。
    prepare(path: string): void {
        this.take(path).catch(() => undefined);
    }

    private take(path: string): Promise<ImageBitmap> {
        const image = this.images.get(path) ?? this.fetch(path);
        this.images.delete(path);
        this.images.set(path, image);
        // 没取到的不留着，下次再取。
        image.catch(() => this.images.get(path) === image && this.images.delete(path));
        for (const [old, bitmap] of this.images) {
            if (this.images.size <= this.keep) break;
            if (old === this.shown) continue; // 关掉了画布就画不出来
            this.images.delete(old);
            bitmap.then(
                (b) => b.close(),
                () => undefined,
            );
        }
        return image;
    }
}
