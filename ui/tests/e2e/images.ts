// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 测试里现做的灰度 PNG：不往仓库里放图片。

import { crc32, deflateSync } from "node:zlib";

function chunk(type: string, data: Buffer): Buffer {
    const body = Buffer.concat([Buffer.from(type, "latin1"), data]);
    const out = Buffer.alloc(8 + body.length);
    out.writeUInt32BE(data.length, 0);
    body.copy(out, 4);
    out.writeUInt32BE(crc32(body), 4 + body.length);
    return out;
}

// value(x, y) 是每个像素的灰度，0~255。
export function grayPng(
    width: number,
    height: number,
    value: (x: number, y: number) => number,
): Buffer {
    const header = Buffer.alloc(13);
    header.writeUInt32BE(width, 0);
    header.writeUInt32BE(height, 4);
    header[8] = 8; // 每个像素 8 位，颜色类型 0：灰度
    const rows = Buffer.alloc((width + 1) * height);
    for (let y = 0; y < height; y++) {
        for (let x = 0; x < width; x++) rows[y * (width + 1) + 1 + x] = value(x, y);
    }
    return Buffer.concat([
        Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
        chunk("IHDR", header),
        chunk("IDAT", deflateSync(rows)),
        chunk("IEND", Buffer.alloc(0)),
    ]);
}

// 一块零件：灰底上几个深色的圆孔，和一条浅色的划痕。
export function partImage(width = 800, height = 600, holes = 4): Buffer {
    return grayPng(width, height, (x, y) => {
        for (let i = 0; i < holes; i++) {
            const cx = (width * (i + 0.5)) / holes;
            if (Math.hypot(x - cx, y - height / 3) < height / 15) return 40;
        }
        const along = (x - width * 0.2) / (width * 0.5);
        const line = height * (0.7 + 0.1 * along);
        if (along > 0 && along < 1 && Math.abs(y - line) < 3) return 230;
        return 150 + ((x * 7 + y * 13) % 11);
    });
}
