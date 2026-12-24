// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 自动存标注：合并连着的改动，一次只发一个，断线重试，别人先改过时停下来。

import { expect, test } from "@playwright/test";
import { LabelSaver, type Marks, type SaveState } from "../../src/annotate/labelSaver";
import { ApiError } from "../../src/api/errors";

const marks = (left: number): Marks => ({
    objects: [{ class_id: 1, box: [left, 0, 1, 1], polygons: [] }],
    none: false,
});

// 假的服务：版本是数字，每存一次加一。before 在每次存之前调用，可以抛错、可以等。
function setup(before: (calls: number) => Promise<void> | void = () => undefined) {
    const service = { revision: 1, saved: [] as number[], calls: 0, online: true };
    const states: SaveState["state"][] = [];
    const done: number[] = [];
    const saver = new LabelSaver(
        {
            async save(m, revision) {
                await before(++service.calls);
                if (revision !== String(service.revision)) {
                    throw new ApiError(412, "FailedPrecondition", "revision_mismatch", "");
                }
                service.saved.push(m.objects[0]!.box[0]);
                return String(++service.revision);
            },
            async revision() {
                if (!service.online) throw new ApiError(0, "Unavailable", "", "");
                return String(service.revision);
            },
        },
        "1",
        (s) => states.push(s.state),
        (m) => done.push(m.objects[0]!.box[0]),
    );
    return { service, states, done, saver };
}

test("停一小会儿才存，连着的改动只存最后的", async () => {
    const { service, states, done, saver } = setup();
    saver.change(marks(1));
    saver.change(marks(2));
    expect(saver.unsaved).toBe(true);
    expect(service.calls).toBe(0);
    await expect.poll(() => done).toEqual([2]);
    expect(service.saved).toEqual([2]);
    expect(states.at(-1)).toBe("saved");
    expect(await saver.flush()).toBe(true);
    expect(service.calls).toBe(1);
});

test("正在存的时候又改了：接着再存一次，不会同时发两个", async () => {
    let release = () => {};
    const held = new Promise<void>((resolve) => (release = resolve));
    const { service, saver } = setup((calls) => (calls === 1 ? held : undefined));
    saver.change(marks(1));
    const first = saver.flush();
    saver.change(marks(2));
    const second = saver.flush();
    expect(service.calls).toBe(1);
    release();
    expect([await first, await second]).toEqual([true, true]);
    expect(service.saved).toEqual([1, 2]);
});

test("连不上服务：改动留着，自己重试；这期间又改的用新的", async () => {
    const { service, states, saver } = setup((calls) => {
        if (calls === 1) throw new ApiError(0, "Unavailable", "", "");
    });
    saver.change(marks(1));
    expect(await saver.flush()).toBe(false);
    expect(states.at(-1)).toBe("offline");
    expect(saver.unsaved).toBe(true);
    saver.change(marks(2));
    await expect.poll(() => service.saved).toEqual([2]);
});

test("别人先改过：不再自动存，选用自己的才盖掉", async () => {
    const { service, states, saver } = setup();
    service.revision = 7;
    saver.change(marks(1));
    expect(await saver.flush()).toBe(false);
    expect(states.at(-1)).toBe("conflict");
    saver.change(marks(2));
    expect(await saver.flush()).toBe(false);
    expect(service.saved).toEqual([]);
    expect(await saver.overwrite()).toBe(true);
    expect(service.saved).toEqual([2]);

    service.revision = 20;
    saver.change(marks(3));
    expect(await saver.flush()).toBe(false);
    saver.discard();
    expect(saver.unsaved).toBe(false);
    expect(await saver.flush()).toBe(true);
    expect(service.saved).toEqual([2]);
});

test("别人先改过，选用自己的时正好断线：连上以后自己盖掉", async () => {
    const { service, states, saver } = setup();
    service.revision = 7;
    saver.change(marks(1));
    expect(await saver.flush()).toBe(false);
    service.online = false;
    expect(await saver.overwrite()).toBe(false);
    expect(states.at(-1)).toBe("offline");
    service.online = true;
    await expect.poll(() => service.saved, { timeout: 10_000 }).toEqual([1]);
    expect(states.at(-1)).toBe("saved");
    // 只盖这一次，以后别人再改还是要问。
    service.revision = 30;
    saver.change(marks(2));
    expect(await saver.flush()).toBe(false);
    expect(states.at(-1)).toBe("conflict");
});

test("正在存的时候说不要了：没存成也不再重试", async () => {
    let fail = () => {};
    const held = new Promise<void>((_, reject) => {
        fail = () => reject(new ApiError(0, "Unavailable", "", ""));
    });
    const { service, states, saver } = setup(() => held);
    saver.change(marks(1));
    const sending = saver.flush();
    saver.discard();
    fail();
    await sending;
    expect(saver.unsaved).toBe(false);
    expect(states.at(-1)).toBe("saving");
    expect(service.calls).toBe(1);
});
