// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一张图的标注自动存：改完停一小会儿就存，一次只发一个请求，存的时候又改了就再存一次。连不上服务时
// 隔几秒再试；别人先改过这张图时停下来，等用户选用谁的。

import type { LabelObject } from "../api/types";
import { ApiError, describeError } from "../api/errors";

// 一张图标成什么样。没有目标时，none 为 true 是人确认过没有（良品图），为 false 是还没标。
export interface Marks {
    objects: readonly LabelObject[];
    none: boolean;
    // 有它就是自动标的，人还没确认，不算标好；每个目标一个，有多大把握（0~1）。
    suggested?: readonly number[];
}

export const NOT_LABELED: Marks = { objects: [], none: false };

export type SaveState =
    { state: "saved" | "saving" | "conflict" } | { state: "offline" | "failed"; message: string };

const SAVE_DELAY_MS = 400;
const RETRY_MS = 3000;

export interface LabelIo {
    // 存一份，revision 是存之前应该是哪个版本；返回存完的版本。
    save(marks: Marks, revision: string): Promise<string>;
    // 服务那边现在的版本。
    revision(): Promise<string>;
}

export class LabelSaver {
    private pending: Marks | null = null;
    private sending: Promise<boolean> | null = null;
    private timer: ReturnType<typeof setTimeout> | undefined;
    // 别人改过这张图：asking 等用户说用谁的，mine 用户说用自己的，存上为止。
    private conflict: "asking" | "mine" | null = null;
    private discarded = false;
    private revision: string;
    private readonly io: LabelIo;
    private readonly onState: (state: SaveState) => void;
    private readonly onSaved: (marks: Marks) => void;

    constructor(
        io: LabelIo,
        revision: string,
        onState: (state: SaveState) => void,
        onSaved: (marks: Marks) => void,
    ) {
        this.io = io;
        this.revision = revision;
        this.onState = onState;
        this.onSaved = onSaved;
    }

    // 还有没存上的。
    get unsaved(): boolean {
        return this.pending !== null || this.sending !== null;
    }

    change(marks: Marks): void {
        this.pending = marks;
        if (this.conflict === "asking") return;
        this.onState({ state: "saving" });
        this.later(SAVE_DELAY_MS);
    }

    // 马上存，都存上了返回 true。
    async flush(): Promise<boolean> {
        clearTimeout(this.timer);
        while (this.unsaved) {
            if (this.conflict === "asking") return false;
            this.sending ??= this.send();
            if (!(await this.sending)) return false;
        }
        return true;
    }

    // 别人改过这张图，还是用自己的。
    async overwrite(): Promise<boolean> {
        this.conflict = "mine";
        return this.flush();
    }

    // 没存上的不要了，也不再重试。之后不能再用它存。
    discard(): void {
        clearTimeout(this.timer);
        this.discarded = true;
        this.pending = null;
        this.conflict = null;
    }

    private later(ms: number): void {
        clearTimeout(this.timer);
        this.timer = setTimeout(() => void this.flush(), ms);
    }

    private async send(): Promise<boolean> {
        const marks = this.pending;
        this.pending = null;
        try {
            if (marks === null) return true;
            this.onState({ state: "saving" });
            if (this.conflict === "mine") this.revision = await this.io.revision();
            this.revision = await this.io.save(marks, this.revision);
            this.conflict = null;
            this.onSaved(marks);
            if (this.pending === null) this.onState({ state: "saved" });
            return true;
        } catch (e) {
            if (this.discarded) return false;
            this.pending ??= marks;
            this.fail(e);
            return false;
        } finally {
            this.sending = null;
        }
    }

    private fail(e: unknown): void {
        if (e instanceof ApiError && e.reason === "revision_mismatch") {
            this.conflict = "asking";
            this.onState({ state: "conflict" });
        } else if (e instanceof ApiError && e.status === 0) {
            this.onState({ state: "offline", message: describeError(e) });
            this.later(RETRY_MS);
        } else {
            const message = e instanceof ApiError ? describeError(e) : String(e);
            this.onState({ state: "failed", message });
        }
    }
}
