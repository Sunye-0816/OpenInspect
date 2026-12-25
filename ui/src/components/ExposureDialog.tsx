// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 看着画面调相机的曝光、增益（任务 042，接口文档 3.31）。拖滑块时只改相机里的值，点“保存”才写进工位文件；不保存就
// 关掉，相机改回原来的值。相机正在检测时不能调，要先停止运行。

import { type FormEvent, useEffect, useId, useMemo, useRef, useState } from "react";
import type { CameraTune, RunStateName, TuneItem } from "../api/types";
import {
    brightnessText,
    exposureNote,
    formatValue,
    fromPosition,
    grabTimeoutOf,
    labelOf,
    parseValue,
    sliderRange,
    toPosition,
    TUNE_KEYS,
    tuneCameras,
    type TuneEdits,
    type TuneKey,
    tuneProblem,
    withTuned,
} from "../exposure";
import type { DecodedImage } from "../live/oiim";
import "../models.css";
import { saveError, saveStationFile } from "../stationFileSave";
import { TuneLoop, type Wanted } from "../tuneLoop";
import { ModalDialog } from "./ModalDialog";
import { TryImageView } from "./TryImageView";

interface Props {
    station: string;
    content: unknown; // 工位文件的内容
    revision: string;
    runState: RunStateName | null; // 还不知道时为 null
    onSaved(): void;
    onCancel(): void;
}

const NO_EDITS: TuneEdits = {};

// 格子里正在填、还没填完；填的数不对。
type Typing = "typing" | "wrong" | null;

// 一项：滑块、可以直接填数的格子。
function Control(props: {
    itemKey: TuneKey;
    item: TuneItem;
    value: number;
    disabled: boolean;
    onChange(value: number): void;
    onTyping(typing: Typing): void;
}) {
    const { itemKey, item, value, onChange, onTyping } = props;
    const id = useId();
    const [draft, setDraft] = useState<string | null>(null); // 正在填、相机还没用上的
    const [problem, setProblem] = useState<string | null>(null);
    const range = sliderRange(itemKey, item);
    const auto = item.auto !== null && item.auto !== "Off";
    const name = itemKey === "exposure" ? "曝光时间" : "增益";
    const note = itemKey === "exposure" ? exposureNote(item, value) : "";

    const finish = () => {
        setDraft(null);
        setProblem(null);
        onTyping(null);
    };
    const commit = () => {
        if (draft === null) return;
        const parsed = parseValue(draft, item);
        if ("problem" in parsed) {
            setProblem(parsed.problem);
            onTyping("wrong");
            return;
        }
        finish();
        if (parsed.value !== value || auto) onChange(parsed.value);
    };
    return (
        <div className="tune-item" role="group" aria-label={name}>
            <label htmlFor={id}>{labelOf(itemKey, item)}</label>
            <div className="tune-value">
                <input
                    id={id}
                    type="text"
                    inputMode="decimal"
                    autoComplete="off"
                    value={draft ?? formatValue(value)}
                    disabled={props.disabled}
                    aria-invalid={problem !== null}
                    onChange={(e) => {
                        setDraft(e.target.value);
                        setProblem(null);
                        onTyping("typing");
                    }}
                    onBlur={commit}
                    onKeyDown={(e) => {
                        if (e.key !== "Enter") return;
                        e.preventDefault(); // 回车是填好了，不是保存
                        commit();
                    }}
                />
                {note !== "" && <span className="capture-about">{note}</span>}
            </div>
            {range !== null && (
                <input
                    type="range"
                    aria-label={`${name}的滑块`}
                    aria-valuetext={formatValue(value)}
                    min={0}
                    max={range.steps}
                    step={1}
                    value={Math.round(
                        toPosition(itemKey, value, range.low, range.high) * range.steps,
                    )}
                    disabled={props.disabled}
                    onChange={(e) => {
                        finish();
                        const at = e.target.valueAsNumber / range.steps;
                        onChange(fromPosition(itemKey, at, range.low, range.high));
                    }}
                />
            )}
            {problem !== null && <p className="error">{problem}</p>}
            {auto && (
                <p className="capture-about">
                    现在是相机自己在调，亮暗会跟着画面变。拖一下滑块就改成固定的。
                    <button
                        type="button"
                        className="tune-fix"
                        disabled={props.disabled}
                        onClick={() => onChange(value)}
                    >
                        固定成现在的值
                    </button>
                </p>
            )}
        </div>
    );
}

export function ExposureDialog({ station, content, revision, runState, onSaved, onCancel }: Props) {
    const cameras = useMemo(() => tuneCameras(content, station), [content, station]);
    const [input, setInput] = useState(cameras[0]?.input ?? "");
    const [attempt, setAttempt] = useState(0); // 点一次“重新打开”加一
    const [tune, setTune] = useState<CameraTune | null>(null);
    const [image, setImage] = useState<DecodedImage | null>(null);
    const [noImage, setNoImage] = useState(false);
    const [problem, setProblem] = useState<string | null>(null); // 相机打不开、断开了
    const [target, setTarget] = useState<Wanted>({}); // 要改成的值，相机还没回话
    const [typing, setTyping] = useState<Partial<Record<TuneKey, Typing>>>({});
    const [busy, setBusy] = useState<"save" | "switch" | null>(null);
    const [error, setError] = useState<string | null>(null);
    // 改好的值，按相机的 input 分：换一台相机看看再回来，改过的还在。
    const [edits, setEditsState] = useState<ReadonlyMap<string, TuneEdits>>(new Map());
    const latestEdits = useRef(edits);
    const loop = useRef<TuneLoop | null>(null);
    const previous = useRef<Promise<void>>(Promise.resolve());

    const stopped = runState === "stopped";
    const several = cameras.length > 1;

    useEffect(() => {
        setTune(null);
        setImage(null);
        setNoImage(false);
        setProblem(null);
        setTarget({});
        setTyping({});
        if (!stopped) return;
        const kept = latestEdits.current.get(input) ?? NO_EDITS;
        const wanted: Wanted = {};
        for (const key of TUNE_KEYS) {
            const edit = kept[key];
            if (edit !== undefined) wanted[key] = edit.value;
        }
        setTarget(wanted);
        // 相机回了话的那几项：之后又改过的留着，等下一次回话。
        const answered = (values: Wanted) =>
            setTarget((now) => {
                const rest = { ...now };
                for (const key of TUNE_KEYS) if (rest[key] === values[key]) delete rest[key];
                return rest;
            });
        const abort = new AbortController();
        const current = new TuneLoop(
            {
                onTune(next, applied) {
                    setTune(next);
                    const changed: TuneEdits = { ...latestEdits.current.get(input) };
                    for (const key of TUNE_KEYS) {
                        const item = next[key];
                        if (applied[key] === undefined || item === null) continue;
                        // 存相机真正用的值：它可能凑到自己的一格上。
                        changed[key] = {
                            feature: item.feature,
                            autoFeature: item.auto_feature,
                            value: item.value,
                        };
                    }
                    latestEdits.current = new Map(latestEdits.current).set(input, changed);
                    setEditsState(latestEdits.current);
                    answered(applied);
                },
                onImage(next) {
                    setImage(next);
                    setNoImage(false);
                },
                onRefused(values, e) {
                    setError(`相机不收这个值。（${e.message}）`);
                    answered(values);
                },
                onNoImage: () => setNoImage(true),
            },
            wanted,
        );
        loop.current = current;
        // 上一台放开了再打开这一台：服务同时只调一台。
        previous.current = previous.current
            .then(() => current.run(station, several ? input : null, abort.signal))
            .catch((e: unknown) => {
                if (abort.signal.aborted) return;
                setTarget({});
                setTyping({});
                setProblem(tuneProblem(e));
            });
        return () => abort.abort();
    }, [station, input, several, stopped, attempt]);

    const change = (key: TuneKey, value: number) => {
        setError(null);
        setTarget((now) => ({ ...now, [key]: value }));
        loop.current?.want({ [key]: value });
    };

    const live = tune !== null && problem === null;
    const shown = image?.header.tune;
    const valueOf = (key: TuneKey, item: TuneItem): number => {
        const auto = item.auto !== null && item.auto !== "Off";
        return target[key] ?? (auto ? shown?.[key] : null) ?? item.value;
    };
    // 填完直接点“保存”也行：点的时候格子先失去焦点，填的数就用上了。
    const changed =
        TUNE_KEYS.some((key) => typing[key] === "typing") ||
        Object.keys(target).length > 0 ||
        [...edits.values()].some((e) => TUNE_KEYS.some((key) => e[key] !== undefined));
    const wrong = TUNE_KEYS.some((key) => typing[key] === "wrong");
    const timeoutMs = grabTimeoutOf(content, station);
    const exposure = tune?.exposure ?? null;
    const tooLong =
        exposure !== null &&
        !exposure.feature.endsWith("Raw") &&
        valueOf("exposure", exposure) >= timeoutMs * 1000;

    async function submit(e: FormEvent) {
        e.preventDefault();
        setBusy("save");
        setError(null);
        // 刚改的值先等相机回话，存的是它真正用的。
        if ((await loop.current?.settled()) === false) {
            setBusy(null);
            return;
        }
        try {
            await saveStationFile(withTuned(content, station, latestEdits.current), revision);
            onSaved();
        } catch (err) {
            setError(saveError(err));
            setBusy(null);
        }
    }

    async function pick(next: string) {
        setBusy("switch");
        setError(null);
        // 这一台刚改的值先改好，不然换走就没了。
        if ((await loop.current?.settled()) !== false) setInput(next);
        setBusy(null);
    }

    return (
        <ModalDialog
            title={`调工位 ${station} 的曝光`}
            className="exposure-dialog"
            onCancel={onCancel}
        >
            <form onSubmit={(e) => void submit(e)}>
                <div className="tune-body">
                    <div className="tune-picture">
                        <TryImageView image={image} shapes={[]} />
                        <p className="tune-brightness" data-testid="tune-brightness">
                            {shown === undefined ? "" : brightnessText(shown)}
                        </p>
                    </div>
                    <div className="tune-controls">
                        {several && (
                            <label>
                                相机
                                <select
                                    value={input}
                                    disabled={busy !== null}
                                    onChange={(e) => void pick(e.target.value)}
                                >
                                    {cameras.map((c) => (
                                        <option key={c.input} value={c.input}>
                                            {c.input}：{c.id}
                                        </option>
                                    ))}
                                </select>
                            </label>
                        )}
                        {!stopped && (
                            <p className="error" data-testid="tune-running">
                                {runState === null
                                    ? "正在连接检测服务。"
                                    : "正在运行，先停止再调。"}
                            </p>
                        )}
                        {stopped && tune === null && problem === null && (
                            <p className="placeholder">正在打开相机…</p>
                        )}
                        {live &&
                            TUNE_KEYS.map((key) => {
                                const item = tune[key];
                                return item === null ? (
                                    <p key={key} className="capture-about">
                                        这台相机不能在这里调
                                        {key === "exposure" ? "曝光时间" : "增益"}。
                                    </p>
                                ) : (
                                    <Control
                                        key={`${key} ${tune.id}`}
                                        itemKey={key}
                                        item={item}
                                        value={valueOf(key, item)}
                                        disabled={busy !== null}
                                        onChange={(value) => change(key, value)}
                                        onTyping={(t) => setTyping((now) => ({ ...now, [key]: t }))}
                                    />
                                );
                            })}
                        {live && (
                            <p className="capture-about">
                                工件会动时曝光要短，不然图会糊；暗就先加光，再加增益，增益大了噪点多。
                            </p>
                        )}
                        {live && tooLong && (
                            <p className="tune-warn">
                                曝光比工位等图的时间（{timeoutMs} 毫秒）还长，运行时可能等不到图。
                            </p>
                        )}
                        {live && noImage && (
                            <p className="tune-warn">等了很久没有图，还在接着拍。</p>
                        )}
                        {problem !== null && (
                            <div className="tune-problem">
                                <p className="error" role="alert">
                                    {problem}
                                </p>
                                <button type="button" onClick={() => setAttempt((n) => n + 1)}>
                                    重新打开
                                </button>
                            </div>
                        )}
                        {error !== null && (
                            <p className="error" role="alert">
                                {error}
                            </p>
                        )}
                    </div>
                </div>
                <div className="actions">
                    <button type="button" onClick={onCancel}>
                        取消
                    </button>
                    <button
                        type="submit"
                        className="primary"
                        disabled={busy !== null || !stopped || !changed || wrong}
                    >
                        {busy === "save" ? "正在保存…" : "保存"}
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}
