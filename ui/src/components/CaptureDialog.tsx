// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 选一个工位的拍照方式（任务 034），存进工位文件。带着打开时读到的版本，别人改过就存不上。要先停止运行。

import { type FormEvent, type ReactNode, useId, useState } from "react";
import { camerasOf, inputOf } from "../stationCamera";
import type { RunStateName, Pairing } from "../api/types";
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
import { saveError, saveStationFile } from "../stationFileSave";
import { ModalDialog } from "./ModalDialog";

interface Props {
    station: string;
    pairing?: Pairing | null;
    content: unknown; // 工位文件的内容
    revision: string;
    runState: RunStateName | null; // 还不知道时为 null
    onSaved(): void;
    onCancel(): void;
}

const ABOUT: Record<CaptureMode, string> = {
    free: "相机自己一直拍。调试、看效果用。",
    timer: "按设定的间隔让所有相机一起拍。",
    wire: "PLC 的输出点或者光电开关接到相机上，来一次拍一张。工件在动、节拍快时用这个，时间最准。",
    command:
        "PLC 用网线给信号，或者在运行画面点“拍一张”，软件叫相机拍一张。工件停稳了再拍时用，不用另外接线。",
};

const SELECTOR_TEXT: Record<string, string> = {
    FrameStart: "FrameStart（一般选这个）",
    FrameBurstStart: "FrameBurstStart",
    "": "不设，用相机里存的",
};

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

export function CaptureDialog({
    pairing,
    station,
    content,
    revision,
    runState,
    onSaved,
    onCancel,
}: Props) {
    const cameras = camerasOf(content, station);
    const multi = cameras.length > 1;
    const saved = captureOf(content, station);
    const [capture, setCapture] = useState<Capture | null>(saved);
    const [busy, setBusy] = useState(false);
    const [error, setError] = useState<string | null>(null);

    const set = (changes: Partial<Capture>) => {
        setCapture({ mode: "free", line: "", selector: "FrameStart", ...capture, ...changes });
        setError(null);
    };
    const mode = capture?.mode ?? null;
    const lines = cameras.map((_, i) => capture?.lines?.[i] ?? capture?.line ?? "");
    const lineWrong = capture?.mode === "wire" && lines.some((l) => !isLineName(l.trim()));
    const win = capture?.windowMs ?? 50;
    const interval = capture?.interval ?? 1000;
    const badNumber =
        mode === "timer"
            ? !Number.isInteger(interval) || interval < 1 || interval > 3600000
            : mode === "wire" && multi && (!Number.isInteger(win) || win < 1 || win > 10000);
    const min = pairing?.min_interval_ms,
        max = pairing?.max_offset_ms;
    const lower = max == null ? null : Math.floor(max) + 1,
        upper = min == null ? null : Math.min(10000, Math.ceil(min / 2) - 1);
    const dropped = mode === null ? [] : droppedFeatures(content, station, mode);
    const stopped = runState === "stopped";
    const same = JSON.stringify(capture) === JSON.stringify(saved);

    async function submit(e: FormEvent) {
        e.preventDefault();
        if (capture === null || lineWrong || badNumber) return;
        setBusy(true);
        setError(null);
        try {
            const next = withCapture(content, station, { ...capture, line: capture.line.trim() });
            await saveStationFile(next, revision);
            onSaved();
        } catch (err) {
            setError(saveError(err));
            setBusy(false);
        }
    }

    const wire: ReactNode = capture?.mode === "wire" && (
        <div className="capture-wire">
            {cameras.map((camera, i) => (
                <label key={i}>
                    {multi ? inputOf(camera) + " 输入点" : "接在相机的哪个输入点"}
                    <input
                        type="text"
                        list="capture-lines"
                        autoComplete="off"
                        spellCheck={false}
                        placeholder="例如 Line1"
                        value={lines[i]}
                        aria-invalid={capture.line !== "" && lineWrong}
                        onChange={(e) => {
                            const value = e.target.value;
                            if (!multi) set({ line: value });
                            else if (i === 0)
                                set({
                                    line: value,
                                    lines: lines.map((l, j) => (!j || l === lines[0] ? value : l)),
                                });
                            else set({ lines: lines.map((l, j) => (j === i ? value : l)) });
                        }}
                    />
                </label>
            ))}
            <datalist id="capture-lines">
                {["Line0", "Line1", "Line2", "Line3"].map((line) => (
                    <option key={line} value={line} />
                ))}
            </datalist>
            {multi && (
                <>
                    <label>
                        配对窗口（毫秒）
                        <input
                            type="number"
                            min={1}
                            max={10000}
                            value={win || ""}
                            onChange={(e) => set({ windowMs: Number(e.target.value) })}
                        />
                    </label>
                    <p className="capture-about">
                        图最多差 {max ?? "—"} ms，两件最短隔 {min ?? "—"} ms。
                        {lower !== null && upper !== null
                            ? lower <= upper
                                ? "建议窗口 " + lower + "～" + upper + " ms。"
                                : "没有合适的窗口，请检查触发间隔。"
                            : "窗口要大于图的时间差，小于两件最短间隔的一半。"}
                    </p>
                    {min != null && min < 2 * win && (
                        <p className="error">两件最短间隔不足窗口的两倍，请调小配对窗口。</p>
                    )}
                </>
            )}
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
                    {([multi ? "timer" : "free", "wire", "command"] as const).map((m) => (
                        <div key={m}>
                            <Choice
                                label={CAPTURE_TEXT[m]}
                                about={ABOUT[m]}
                                checked={mode === m}
                                onPick={() => set({ mode: m })}
                            />
                            {m === "timer" && mode === "timer" && (
                                <label>
                                    拍照间隔（毫秒）
                                    <input
                                        type="number"
                                        min={1}
                                        max={3600000}
                                        value={interval || ""}
                                        onChange={(e) => set({ interval: Number(e.target.value) })}
                                    />
                                </label>
                            )}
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
                        disabled={
                            busy || !stopped || capture === null || same || lineWrong || badNumber
                        }
                    >
                        {busy ? "正在保存…" : "保存"}
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}
