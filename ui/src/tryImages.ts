// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 试跑用的图：留着的帧、样图、运行记录里的图，都按长边不超过 maxSide 取。

import { api } from "./api/client";
import type { TryImageRef } from "./api/types";
import type { DecodedImage } from "./live/oiim";

// 在试跑面板里选的图。
export interface TryImage {
    ref: TryImageRef;
    title: string;
}

export function loadTryImage(
    station: string,
    ref: TryImageRef,
    maxSide: number,
): Promise<DecodedImage> {
    if ("record" in ref) return api.recordImage(ref.record, maxSide);
    return "frame" in ref
        ? api.frameImage(station, ref.frame, maxSide)
        : api.sampleImage(ref.sample, maxSide);
}
