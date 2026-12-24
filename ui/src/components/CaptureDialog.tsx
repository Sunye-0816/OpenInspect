// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 选一个工位的拍照方式（任务 034），存进工位文件。存的时候才锁工位文件，存完就解开；带着打开时读到的版本，
// 别人改过就存不上。要先停止运行。

import { type FormEvent, type ReactNode, useId, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { LockInfo, RunStateName } from "../api/types";
import {
    type Capture,
    CAPTURE_TEXT,
    type CaptureMode,
    captureOf,
    droppedFeatures,
    isLineName,
    withCapture,
} from "../captureMode";
import "../models.css";
import { ModalDialog } from "./ModalDialog";

interface Props {
    station: string;
    content: unknown; // 工位文件的内容
    revision: string;
    runState: RunStateName | null; // 还不知道时为 null
    onSaved(): void;
    onCancel(): void;
}

const ABOUT: Record<CaptureMode, string> = {
    free: "相机自己一直拍。调试、看效果用。",
    wire: "PLC 的输出点或者光电开关接到相机上，来一次拍一张。工件在动、节拍快时用这个，时间最准。",
    command:
        "PLC 用网线给信号，或者在运行画面点“拍一张”，软件叫相机拍一张。工件停稳了再拍时用，不用另外接线。",
};

const SELECTOR_TEXT: Record<string, string> = {
    FrameStart: "FrameStart（一般选这个）",
    FrameBurstStart: "FrameBurstStart",
    "": "不设，用相机里存的",
};

function saveError(e: unknown): string {
    if (!(e instanceof ApiError)) return `没存上：${String(e)}`;
    if (e.reason === "locked") {
        const lock = (e.body as { lock?: LockInfo } | null)?.lock;
        return `没存上：${lock?.user ?? "别人"}正在改工位文件，等改完再存。`;
    }
    const detail = e.status === 400 ? `（${e.message}）` : "";
    return `没存上：${describeError(e)}${detail}`;
}

function Choice(props: { label: string; about: string; checked: boolean; onPick(): void }) {
    const id = useId();
    return (
        <div className="capture-choice">
            <label>
                <input
                    type="radio"
                    name="capture"
                    checked={props.checked}
                    aria-describedby={id}
                    onChange={props.onPick}
                />
                {props.label}
            </label>
            <p id={id} className="capture-about">
                {props.about}
            </p>
        </div>
    );
}

export function CaptureDialog({ station, content, revision, runState, onSaved, onCancel }: Props) {
    const saved = captureOf(content, station);
    const [capture, setCapture] = useState<Capture | null>(saved);
    const [busy, setBusy] = useState(false);
    const [error, setError] = useState<string | null>(null);

    const set = (changes: Partial<Capture>) => {
        setCapture({ mode: "free", line: "", selector: "FrameStart", ...capture, ...changes });
        setError(null);
    };
    const mode = capture?.mode ?? null;
    const lineWrong = capture?.mode === "wire" && !isLineName(capture.line.trim());
    const dropped = mode === null ? [] : droppedFeatures(content, station, mode);
    const stopped = runState === "stopped";
    const same = JSON.stringify(capture) === JSON.stringify(saved);

    async function submit(e: FormEvent) {
        e.preventDefault();
        if (capture === null || lineWrong) return;
        setBusy(true);
        setError(null);
        let lock: string | null = null;
        try {
            lock = (await api.lockStationFile()).lock.id;
            const next = withCapture(content, station, { ...capture, line: capture.line.trim() });
            await api.saveStationFile(next, revision);
            onSaved();
        } catch (err) {
            setError(saveError(err));
            setBusy(false);
        } finally {
            if (lock !== null) api.unlockStationFile(lock).catch(() => undefined);
        }
    }

    const wire: ReactNode = capture?.mode === "wire" && (
        <div className="capture-wire">
            <label>
                接在相机的哪个输入点
                <input
                    type="text"
                    list="capture-lines"
                    autoComplete="off"
                    spellCheck={false}
                    placeholder="例如 Line1"
                    value={capture.line}
                    aria-invalid={capture.line !== "" && lineWrong}
                    onChange={(e) => set({ line: e.target.value })}
                />
            </label>
            <datalist id="capture-lines">
                {["Line0", "Line1", "Line2", "Line3"].map((line) => (
                    <option key={line} value={line} />
                ))}
            </datalist>
            <p className="capture-about">名字看相机手册，就是 TriggerSource 的值。</p>
            <label>
                触发选择器（TriggerSelector）
                <select
                    value={capture.selector}
                    onChange={(e) => set({ selector: e.target.value })}
                >
                    {[...new Set([...Object.keys(SELECTOR_TEXT), capture.selector])].map((s) => (
                        <option key={s} value={s}>
                            {SELECTOR_TEXT[s] ?? s}
                        </option>
                    ))}
                </select>
            </label>
        </div>
    );
    return (
        <ModalDialog title={`工位 ${station} 的拍照方式`} onCancel={onCancel}>
            <form onSubmit={(e) => void submit(e)}>
                {saved === null && (
                    <p className="capture-about" data-testid="capture-unset">
                        还没在这里选过：现在按相机里存的设置和工位文件里写的参数拍。
                    </p>
                )}
                <fieldset className="capture-choices" aria-label="拍照方式" disabled={busy}>
                    {(["free", "wire", "command"] as const).map((m) => (
                        <div key={m}>
                            <Choice
                                label={CAPTURE_TEXT[m]}
                                about={ABOUT[m]}
                                checked={mode === m}
                                onPick={() => set({ mode: m })}
                            />
                            {m === "wire" && wire}
                        </div>
                    ))}
                </fieldset>
                {mode === "command" && (
                    <p className="capture-about">
                        PLC 的地址在“对接”页设。一次只做一件：上一件没做完时来的信号不拍，会告诉
                        PLC。
                    </p>
                )}
                {dropped.length > 0 && (
                    <p className="capture-about">
                        工位文件里写的 {dropped.join("、")} 只有接线触发用得上，会去掉。
                    </p>
                )}
                {!stopped && (
                    <p className="error" data-testid="capture-running">
                        {runState === null ? "正在连接检测服务。" : "正在运行，先停止再改。"}
                    </p>
                )}
                {error !== null && (
                    <p className="error" role="alert">
                        {error}
                    </p>
                )}
                <div className="actions">
                    <button type="button" onClick={onCancel}>
                        取消
                    </button>
                    <button
                        type="submit"
                        className="primary"
                        disabled={busy || !stopped || capture === null || same || lineWrong}
                    >
                        {busy ? "正在保存…" : "保存"}
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}
