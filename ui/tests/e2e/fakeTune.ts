// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 假服务里调曝光的那几个接口（接口文档 3.31）：相机的曝光、增益，拍出来的图亮暗跟着曝光走。

import type { CameraTune, TuneItem } from "../../src/api/types";
import type { FakeImage } from "./fakeStation";

export interface FakeReply {
    status: number;
    body: unknown;
}

const tuneError = (status: number, code: string, reason: string, message: string): FakeReply => ({
    status,
    body: { error: { code, reason, message } },
});

export const tuneGone = () =>
    tuneError(404, "NotFound", "tune_gone", "the camera is not being tuned any more");

export const EXPOSURE: TuneItem = {
    feature: "ExposureTime",
    value: 5000,
    min: 20,
    max: 10_000_000,
    step: 0,
    unit: "us",
    auto_feature: "ExposureAuto",
    auto: "Off",
};
export const GAIN: TuneItem = {
    feature: "Gain",
    value: 0,
    min: 0,
    max: 24,
    step: 0,
    unit: "dB",
    auto_feature: "GainAuto",
    auto: "Off",
};

export interface FakeCamera {
    exposure: TuneItem | null;
    gain: TuneItem | null;
}

export class FakeTune {
    // 每个 input 的相机；一台相机的工位请求里没有 input，用 "image"。
    readonly cameras = new Map<string, FakeCamera>([
        ["image", { exposure: { ...EXPOSURE }, gain: { ...GAIN } }],
    ]);
    // 收到的请求，拍照的不记：open、open side、set {...}、close。
    readonly log: string[] = [];
    shots = 0;
    // 测试放进来的回复，用一个少一个；没有时照常做。
    readonly openReplies: FakeReply[] = [];
    readonly setReplies: FakeReply[] = [];
    readonly shotReplies: FakeReply[] = [];
    // 不是 null 时拍照先不回复，和曝光很长一样。
    shotGate: Promise<void> | null = null;
    private id = 0;
    private input: string | null = null; // 正在调的
    private image: FakeImage;

    constructor(image: FakeImage) {
        this.image = image;
    }

    get opened(): string | null {
        return this.input;
    }

    // path 是 /camera/tune 后面的那一段。
    async route(
        method: string,
        station: string,
        path: string,
        body: Record<string, unknown> | null,
        json: (status: number, body: unknown) => void,
        sendImage: (header: Record<string, unknown>, image: FakeImage) => void,
    ): Promise<void> {
        const reply = (r: FakeReply) => json(r.status, r.body);
        if (method === "POST" && path === "") {
            const input = typeof body?.input === "string" ? body.input : null;
            this.log.push(input === null ? "open" : `open ${input}`);
            const refused = this.openReplies.shift();
            if (refused !== undefined) {
                reply(refused);
                return;
            }
            this.id += 1;
            this.input = input ?? "image";
            json(200, this.state(station));
            return;
        }
        const id = `/tune-${this.id}`;
        if (method === "DELETE") {
            if (path === id) this.input = null;
            this.log.push("close");
            json(204, null);
            return;
        }
        const camera = this.cameras.get(this.input ?? "");
        if (camera === undefined || !path.startsWith(id)) {
            reply(tuneGone());
            return;
        }
        if (method === "PUT") {
            this.log.push(`set ${JSON.stringify(body)}`);
            const refused = this.setReplies.shift();
            if (refused !== undefined) {
                reply(refused);
                return;
            }
            for (const key of ["exposure", "gain"] as const) {
                const value = body?.[key];
                const item = camera[key];
                if (typeof value !== "number" || item === null) continue;
                // 有步长的相机凑到自己的一格上。
                item.value = item.step > 0 ? Math.round(value / item.step) * item.step : value;
                if (item.auto !== null) item.auto = "Off";
            }
            json(200, this.state(station));
            return;
        }
        await this.shotGate;
        if (this.input === null) {
            reply(tuneGone());
            return;
        }
        const refused = this.shotReplies.shift();
        if (refused !== undefined) {
            reply(refused);
            return;
        }
        this.shots += 1;
        const light = (camera.exposure?.value ?? 5000) / 5000;
        const { image } = this;
        const all = image.render(64, 48).map((p) => Math.min(255, p * light));
        sendImage(
            {
                station,
                tune: {
                    exposure: camera.exposure?.value ?? null,
                    gain: camera.gain?.value ?? null,
                    mean: all.reduce((sum, p) => sum + p, 0) / all.length / 255,
                    saturated: all.filter((p) => p === 255).length / all.length,
                },
            },
            {
                ...image,
                render: (w, h) => image.render(w, h).map((p) => Math.min(255, p * light)),
            },
        );
    }

    private state(station: string): CameraTune {
        const camera = this.cameras.get(this.input ?? "") ?? { exposure: null, gain: null };
        return { id: `tune-${this.id}`, station, idle_sec: 30, ...structuredClone(camera) };
    }
}
