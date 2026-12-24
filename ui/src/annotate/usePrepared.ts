// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 画面停下来就让助手先算好这一块，用的时候不用等；没在用的时候接着算下一张。

import { useEffect, useRef } from "react";
import { api } from "../api/client";
import { contains, type Rect, sameRegion } from "./assist";
import type { Size } from "./shapes";

const SETTLE_MS = 400; // 画面停下来多久才先算
const QUIET_MS = 3000; // 没在用多久才去算下一张：算的时候再点要等它

export interface AssistTarget {
    dataset: string;
    path: string | null;
    image: Size | null; // 这张图读好了才有
    next: string | null; // 下一张
}

// quiet：现在没有还没收下的。返回的函数按算好的换一下要看的那一块：差不多一样时用算好的，at 是一定要
// 包住的地方。
export function usePrepared(
    ready: boolean,
    { dataset, path, image, next }: AssistTarget,
    region: Rect | null,
    quiet: boolean,
): (at: Rect) => Rect | null {
    // undefined：这张图还没算过。
    const prepared = useRef<{ image: Size; region: Rect | null } | undefined>(undefined);
    const key = JSON.stringify(region);

    function reuse(wanted: Rect | null): Rect | null | undefined {
        const done = prepared.current;
        if (done === undefined || image === null || done.image !== image) return undefined;
        return sameRegion(done.region, wanted, image) ? done.region : undefined;
    }

    useEffect(() => {
        if (!ready) prepared.current = undefined; // 助手重开过，要从头算
        if (!ready || path === null || image === null) return;
        const wanted = JSON.parse(key) as Rect | null;
        if (reuse(wanted) !== undefined) return;
        const timer = setTimeout(() => {
            prepared.current = { image, region: wanted };
            // 没算成不要紧，用的时候会再算，那时候再说原因。
            api.prepareImage({ dataset, image: path, region: wanted }).catch(() => undefined);
        }, SETTLE_MS);
        return () => clearTimeout(timer);
    }, [ready, dataset, path, image, key]);

    useEffect(() => {
        if (!ready || image === null || next === null || !quiet) return;
        const timer = setTimeout(() => {
            api.prepareImage({ dataset, image: next, region: null }).catch(() => undefined);
        }, QUIET_MS);
        return () => clearTimeout(timer);
    }, [ready, dataset, image, key, next, quiet]);

    return (at) => {
        const done = reuse(region);
        return done !== undefined && contains(done, at) ? done : region;
    };
}
