// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 每件的结果和每秒的统计：每一帧才通知一次。浏览器的“下一帧”换成手动的。

import { expect, test } from "@playwright/test";
import type { CycleMessage, StatsMessage, TriggerMissedMessage } from "../../src/live/messages";
import { LiveStore } from "../../src/live/stationLive";
import { manualFrames } from "./frames";

function cycle(station: string, seq: number, outcome: CycleMessage["outcome"]): CycleMessage {
    return {
        type: "cycle",
        time: "2026-12-11T09:00:00.000+08:00",
        station,
        seq,
        frame_id: seq,
        part_id: null,
        trigger_id: null,
        outcome,
        error: null,
        flow_ms: 1,
        latency_ms: 2,
        outputs: {},
    };
}

test("结果和统计：一帧里来几条都只通知一次，没变的工位还是原来的对象", () => {
    const frames = manualFrames();
    const store = new LiveStore(frames.schedule);
    let notified = 0;
    store.subscribe(() => notified++);

    store.apply(cycle("top", 1, "pass"));
    store.apply(cycle("top", 2, "fail"));
    store.apply(cycle("side", 1, "error"));
    expect(store.getSnapshot().size).toBe(0); // 下一帧才换快照
    expect(frames.waiting).toBe(1);
    frames.flush();
    expect(notified).toBe(1);
    const first = store.getSnapshot();
    expect(first.get("top")?.cycle?.seq).toBe(2);
    expect(first.get("side")?.cycle?.outcome).toBe("error");

    const interval = { cycles: 10 } as StatsMessage["stations"][number]["interval"];
    store.apply({
        type: "stats",
        time: "2026-12-11T09:00:01.000+08:00",
        stations: [{ id: "top", state: "running", interval, total: interval }],
    });
    frames.flush();
    const second = store.getSnapshot();
    expect(notified).toBe(2);
    expect(second.get("top")?.interval).toBe(interval);
    expect(second.get("top")?.cycle?.seq).toBe(2);
    expect(second.get("side")).toBe(first.get("side"));

    // 新的一次运行开始：上一次的判定和统计清掉。
    store.apply({
        type: "run_state",
        time: "2026-12-11T09:01:00.000+08:00",
        state: "starting",
        by: "eng",
        error: null,
    });
    frames.flush();
    expect(store.getSnapshot().size).toBe(0);
});

test("没拍成的信号：留到后来的信号做完一件", () => {
    const frames = manualFrames();
    const store = new LiveStore(frames.schedule);
    const missed = (reason: TriggerMissedMessage["reason"]) => {
        store.apply({
            type: "trigger_missed",
            time: "2026-12-11T09:00:00.000+08:00",
            station: "top",
            trigger_id: null,
            reason,
        });
        frames.flush();
        return store.getSnapshot().get("top");
    };
    store.apply(cycle("top", 1, "pass"));
    const done = (seq: number) => {
        store.apply(cycle("top", seq, "pass"));
        frames.flush();
        return store.getSnapshot().get("top");
    };
    // 上一件还没做完就来的信号：先做完的是上一件，不清掉。
    expect(missed("busy")).toMatchObject({ cycle: { seq: 1 }, missed: { reason: "busy" } });
    expect(done(2)).toMatchObject({ cycle: { seq: 2 }, missed: { reason: "busy" } });
    expect(done(3)).toMatchObject({ cycle: { seq: 3 }, missed: null });
    // 上一件后来也没拍成。
    missed("busy");
    expect(missed("no_image")?.missed?.reason).toBe("no_image");
    expect(done(4)?.missed).toBeNull();
});
