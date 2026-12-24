// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 每个工位最近一件的结果（cycle）、最近一次没拍成的信号和最近一秒的统计（stats 的 interval）。消息来得快
// （每个工位每秒十来件），先记下来，浏览器下一次画页面时才通知 React，一帧最多一次；中间的直接被新的盖掉，不排队。
// 给 React 的 useSyncExternalStore 用：快照只在通知时换新，其中没变的工位还是原来的对象。

import type { StationStats } from "../api/types";
import type { CycleMessage, ServerMessage, TriggerMissedMessage } from "./messages";

export interface StationLive {
    cycle: CycleMessage | null;
    missed: TriggerMissedMessage | null; // 后来的信号做完一件就清掉
    interval: StationStats | null;
}

export type LiveSnapshot = ReadonlyMap<string, StationLive>;

export const NO_LIVE: StationLive = { cycle: null, missed: null, interval: null };

// 安排一次回调。默认是浏览器下一次画页面之前（页面在后台时不画，也就不通知）；单元测试换成手动的。
export type FrameScheduler = (callback: () => void) => void;

export const nextFrame: FrameScheduler = (callback) => {
    requestAnimationFrame(() => callback());
};

export class LiveStore {
    private readonly working = new Map<string, StationLive>();
    private snapshot: LiveSnapshot = new Map();
    // 这些工位最近一次没拍成是因为上一件还没做完：接着来的结果是那一件的，不清 missed。
    private readonly busy = new Set<string>();
    private readonly listeners = new Set<() => void>();
    private readonly schedule: FrameScheduler;
    private scheduled = false;

    constructor(schedule: FrameScheduler = nextFrame) {
        this.schedule = schedule;
    }

    apply(m: ServerMessage): void {
        switch (m.type) {
            case "cycle":
                if (this.busy.delete(m.station))
                    this.update(m.station, (s) => ({ ...s, cycle: m }));
                else this.update(m.station, (s) => ({ ...s, cycle: m, missed: null }));
                break;
            case "trigger_missed":
                if (m.reason === "busy") this.busy.add(m.station);
                else this.busy.delete(m.station);
                this.update(m.station, (s) => ({ ...s, missed: m }));
                break;
            case "stats":
                for (const s of m.stations) {
                    this.update(s.id, (old) => ({ ...old, interval: s.interval }));
                }
                break;
            case "run_state":
                // 新的一次运行从头算：上一次的判定和每秒统计不再显示（预览图留着，等新的来了再换）。
                if (m.state === "starting" && this.working.size > 0) {
                    this.working.clear();
                    this.busy.clear();
                    this.changed();
                }
                break;
            default:
                break;
        }
    }

    subscribe = (listener: () => void): (() => void) => {
        this.listeners.add(listener);
        return () => {
            this.listeners.delete(listener);
        };
    };

    getSnapshot = (): LiveSnapshot => this.snapshot;

    private update(id: string, change: (old: StationLive) => StationLive): void {
        this.working.set(id, change(this.working.get(id) ?? NO_LIVE));
        this.changed();
    }

    private changed(): void {
        if (this.scheduled) return;
        this.scheduled = true;
        this.schedule(() => {
            this.scheduled = false;
            this.snapshot = new Map(this.working);
            for (const listener of this.listeners) listener();
        });
    }
}
