// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 调曝光时和服务来回的那一圈（接口文档 3.31）：打开相机，有要改的值就先改，然后拍一张，一直到叫停。一次只有一个
// 请求，改得再快也只发最后一次的值，不会排队。

import { api } from "./api/client";
import { ApiError } from "./api/errors";
import type { CameraTune } from "./api/types";
import type { TuneKey } from "./exposure";
import type { DecodedImage } from "./live/oiim";

export type Wanted = Partial<Record<TuneKey, number>>;

export interface TuneEvents {
    // 相机现在的值。applied 是刚改好的那几项，刚打开时为空。
    onTune(tune: CameraTune, applied: Wanted): void;
    onImage(image: DecodedImage): void;
    // 这个值相机不收，接着拍。
    onRefused(wanted: Wanted, error: ApiError): void;
    // 等了很久没有图，接着再拍。
    onNoImage(): void;
}

const MIN_INTERVAL_MS = 100; // 一秒最多拍 10 张，看着已经够连贯
const PREVIEW_SIDE = 1024;

const sleep = (ms: number) => new Promise((resolve) => setTimeout(resolve, ms));

export class TuneLoop {
    private readonly events: TuneEvents;
    private wanted: Wanted;
    private unsettled: boolean;
    private ended = false;
    private waiting: ((ok: boolean) => void)[] = [];

    // wanted：打开以后先改成这些值。
    constructor(events: TuneEvents, wanted: Wanted = {}) {
        this.events = events;
        this.wanted = wanted;
        this.unsettled = Object.keys(wanted).length > 0;
    }

    // 下一圈改成这个值。
    want(change: Wanted): void {
        this.wanted = { ...this.wanted, ...change };
        this.unsettled = true;
    }

    // 要改的值有了结果时返回：都改好了为 true；相机不收，或者没来得及改就停了为 false。
    settled(): Promise<boolean> {
        if (this.ended || !this.unsettled) return Promise.resolve(true);
        return new Promise((resolve) => this.waiting.push(resolve));
    }

    // 一直做到叫停，返回时相机已经放开。打不开、相机断开时抛 ApiError。
    async run(station: string, input: string | null, signal: AbortSignal): Promise<void> {
        try {
            await this.loop(station, input, signal);
        } finally {
            this.ended = true;
            this.release(!this.unsettled);
        }
    }

    private async loop(station: string, input: string | null, signal: AbortSignal): Promise<void> {
        if (signal.aborted) return;
        const first = await api.openTune(station, input);
        const { id } = first;
        // 叫停时马上放开，不等正在拍的那张：曝光可能有好几秒。
        const closed = new Promise<void>((resolve) => {
            const close = () => {
                api.closeTune(station, id)
                    .catch(() => undefined) // 服务过一会儿自己会放开
                    .then(() => resolve());
            };
            if (signal.aborted) close();
            else signal.addEventListener("abort", close, { once: true });
        });
        try {
            if (!signal.aborted) this.events.onTune(first, {});
            while (!signal.aborted) {
                const begin = performance.now();
                await this.change(station, id, signal);
                await this.shoot(station, id, signal);
                await sleep(Math.max(0, begin + MIN_INTERVAL_MS - performance.now()));
            }
        } catch (e) {
            if (!signal.aborted) throw e; // 叫停以后编号就没了，后面的请求出错是正常的
        }
        await closed;
    }

    private async change(station: string, id: string, signal: AbortSignal): Promise<void> {
        const wanted = this.wanted;
        if (signal.aborted || Object.keys(wanted).length === 0) return;
        this.wanted = {};
        let ok = true;
        try {
            const tune = await api.setTune(station, id, wanted);
            if (!signal.aborted) this.events.onTune(tune, wanted);
        } catch (e) {
            // 400、409：值不对，或者相机现在不让改。
            if (!(e instanceof ApiError) || (e.status !== 400 && e.status !== 409)) throw e;
            ok = false;
            if (!signal.aborted) this.events.onRefused(wanted, e);
        }
        if (Object.keys(this.wanted).length === 0) this.release(ok);
    }

    private async shoot(station: string, id: string, signal: AbortSignal): Promise<void> {
        if (signal.aborted) return;
        try {
            const image = await api.tuneShot(station, id, PREVIEW_SIDE);
            if (!signal.aborted) this.events.onImage(image);
        } catch (e) {
            if (!(e instanceof ApiError) || e.reason !== "no_image") throw e;
            if (!signal.aborted) this.events.onNoImage();
        }
    }

    private release(ok: boolean): void {
        this.unsettled = false;
        for (const done of this.waiting.splice(0)) done(ok);
    }
}
