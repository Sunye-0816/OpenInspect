// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 试跑面板（接口文档 3.8、3.12）：列出这个工位留着的帧和样图（缩略图），选一张，大一点显示在下面。

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { FrameInfo, SampleInfo, TryImageRef } from "../api/types";
import { imageKey, tryErrorOf } from "../flow/tryRun";
import { type DecodedImage, toRgba } from "../live/oiim";
import { timeText } from "../text";

// 缩略图、面板里的图要的长边（服务缩小到不超过它）。
const THUMB_SIDE = 160;
const VIEW_SIDE = 1024;

interface Props {
    station: string;
    // 正在运行（包括正在开始、正在停止）：开始运行以后留着的帧会换，停止时重新读。
    running: boolean;
}

// 列表里的一张图：留着的帧，或者样图。每次运行检测序号都从 1 开始，所以键里带上时间。
interface Choice {
    ref: TryImageRef;
    key: string;
    title: string;
    tooltip: string;
}

function choicesOf(frames: readonly FrameInfo[], samples: readonly SampleInfo[]): Choice[] {
    return [
        ...frames.map((f): Choice => {
            const ref = { frame: f.seq };
            return {
                ref,
                key: `${imageKey(ref)}@${f.time}`,
                title: `第 ${f.seq} 件`,
                tooltip: `留着的帧：第 ${f.seq} 件，${timeText(f.time)}，${f.width}×${f.height}`,
            };
        }),
        ...samples.map((s): Choice => {
            const ref = { sample: s.id };
            return {
                ref,
                key: sampleKey(s),
                title: s.name === "" ? `样图 ${s.id}` : s.name,
                tooltip: `样图 ${s.name}，${s.width}×${s.height}，${s.uploaded_by} ${timeText(s.time)} 传的`,
            };
        }),
    ];
}

function sampleKey(s: SampleInfo): string {
    return `${imageKey({ sample: s.id })}@${s.time}`;
}

function loadImage(station: string, ref: TryImageRef, maxSide: number): Promise<DecodedImage> {
    return "frame" in ref
        ? api.frameImage(station, ref.frame, maxSide)
        : api.sampleImage(ref.sample, maxSide);
}

// 一张图画在和它一样大的画布上，显示多大由样式定（object-fit: contain）。
function ImageCanvas(props: { image: DecodedImage | null; className: string; testId?: string }) {
    const { image } = props;
    const ref = useRef<HTMLCanvasElement>(null);
    useEffect(() => {
        const canvas = ref.current;
        if (canvas === null || image === null) return;
        const { width, height } = image.header;
        canvas.width = width;
        canvas.height = height;
        canvas.getContext("2d")?.putImageData(new ImageData(toRgba(image), width, height), 0, 0);
    }, [image]);
    return (
        <canvas
            ref={ref}
            className={image === null ? `${props.className} empty` : props.className}
            data-testid={props.testId}
        />
    );
}

function errorText(e: unknown): string {
    return e instanceof ApiError ? describeError(e) : String(e);
}

// 帧、样图在列出来以后没了（开始运行换掉了帧、样图被挤掉了）。
function isGone(e: unknown): boolean {
    return e instanceof ApiError && (e.reason === "frame_gone" || e.reason === "sample_not_found");
}

export function TryPanel({ station, running }: Props) {
    const [frames, setFrames] = useState<FrameInfo[]>([]);
    const [samples, setSamples] = useState<SampleInfo[]>([]);
    const [listError, setListError] = useState<string | null>(null);
    const [thumbs, setThumbs] = useState<ReadonlyMap<string, DecodedImage>>(new Map());
    const [chosenKey, setChosenKey] = useState<string | null>(null);
    const [view, setView] = useState<DecodedImage | null>(null);
    const [viewError, setViewError] = useState<string | null>(null);
    const [notice, setNotice] = useState<string | null>(null);

    const choices = useMemo(() => choicesOf(frames, samples), [frames, samples]);
    const chosen = choices.find((c) => c.key === chosenKey) ?? null;

    // 打开时、开始和停止运行时读一遍。只用最后一次读到的。
    const reads = useRef(0);
    const refresh = useCallback(async () => {
        const n = ++reads.current;
        try {
            const [f, s] = await Promise.all([api.frames(station), api.samples()]);
            if (n !== reads.current) return;
            setFrames(f.frames);
            setSamples(s.samples);
            setListError(null);
        } catch (e) {
            if (n === reads.current) setListError(errorText(e));
        }
    }, [station]);
    useEffect(() => {
        void refresh();
    }, [refresh, running]);

    // 没选或者选的没了：选最新的一帧，没有帧时选最新的样图。
    useEffect(() => {
        if (chosenKey !== null && choices.some((c) => c.key === chosenKey)) return;
        setChosenKey(choices[0]?.key ?? null);
    }, [choices, chosenKey]);

    // 缩略图每张取一次；列表里没有了的丢掉。
    const requested = useRef(new Set<string>());
    useEffect(() => {
        const keys = new Set(choices.map((c) => c.key));
        for (const key of requested.current) if (!keys.has(key)) requested.current.delete(key);
        setThumbs((m) =>
            [...m.keys()].every((key) => keys.has(key))
                ? m
                : new Map([...m].filter(([key]) => keys.has(key))),
        );
        for (const c of choices) {
            if (requested.current.has(c.key)) continue;
            requested.current.add(c.key);
            loadImage(station, c.ref, THUMB_SIDE).then(
                (image) => {
                    if (requested.current.has(c.key))
                        setThumbs((m) => new Map(m).set(c.key, image));
                },
                () => requested.current.delete(c.key),
            );
        }
    }, [choices, station]);

    // 选的图：取大一点的显示。
    const chosenRef = chosen?.ref ?? null;
    useEffect(() => {
        setView(null);
        setViewError(null);
        if (chosenRef === null) return;
        let cancelled = false;
        loadImage(station, chosenRef, VIEW_SIDE).then(
            (image) => {
                if (!cancelled) setView(image);
            },
            (e: unknown) => {
                if (cancelled) return;
                if (!isGone(e)) {
                    setViewError(`取图出错：${errorText(e)}`);
                    return;
                }
                // 说明原因，重新列一遍（会换成最新的一张）。
                setNotice(tryErrorOf(e).text);
                void refresh();
            },
        );
        return () => {
            cancelled = true;
        };
        // chosenRef 每次渲染都是新对象，按键比较。
    }, [chosenKey, station, refresh]);

    return (
        <section className="try-panel" aria-label="试跑" data-testid="try-panel">
            {choices.length === 0 ? (
                <p className="try-empty" data-testid="try-empty">
                    还没有能试跑的图：运行几件留下帧。
                </p>
            ) : (
                <ul className="try-choices" data-testid="try-choices">
                    {choices.map((c) => (
                        <li key={c.key}>
                            <button
                                type="button"
                                className="try-choice"
                                aria-pressed={c.key === chosenKey}
                                title={c.tooltip}
                                onClick={() => {
                                    setNotice(null);
                                    setChosenKey(c.key);
                                }}
                                data-key={c.key}
                            >
                                <ImageCanvas
                                    image={thumbs.get(c.key) ?? null}
                                    className="try-thumb"
                                />
                                <span className="try-choice-name">{c.title}</span>
                            </button>
                        </li>
                    ))}
                </ul>
            )}
            {listError !== null && (
                <p className="error" data-testid="try-list-error">
                    读帧和样图出错：{listError}
                </p>
            )}
            {notice !== null && (
                <p className="error" role="alert" data-testid="try-notice">
                    {notice}
                </p>
            )}
            {viewError !== null && (
                <p className="error" data-testid="try-view-error">
                    {viewError}
                </p>
            )}
            <div className="try-view">
                <ImageCanvas image={view} className="try-image" testId="try-image" />
            </div>
        </section>
    );
}
