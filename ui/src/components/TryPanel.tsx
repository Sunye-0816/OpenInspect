// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 试跑面板（接口文档 3.8、3.11、3.12）：列出这个工位留着的帧和样图（缩略图），选一张，大一点显示在下面；把图片
// 文件拖进来（或者点“上传样图”选文件）传成样图，样图能删。点“试跑”，或者打开“改了就试跑”（停手半秒以后自动跑），
// 用正在改的流程在选的图上跑一次。运行中不能试跑。同一时间只发一个试跑请求：跑着的时候又改了，这次的结果不用，
// 跑完再跑最新的。结果画在图上，能按节点开关，能铺满窗口放大看（TryZoom）。

import { useCallback, useEffect, useLayoutEffect, useMemo, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError, isTokenRejected } from "../api/errors";
import type { FrameInfo, SampleInfo, TryImageRef, TryResult } from "../api/types";
import {
    filterTryNodes,
    imageKey,
    outputBrief,
    sampleFileProblem,
    sampleName,
    tryContent,
    type TryError,
    tryErrorOf,
    uploadErrorOf,
} from "../flow/tryRun";
import { type DecodedImage, toRgba } from "../live/oiim";
import { MAX_SHAPES, overlayShapes, type Shape } from "../live/overlay";
import { formatFixed, timeText } from "../text";
import { loadTryImage, type TryImage } from "../tryImages";
import { CameraTabs } from "./CameraTabs";
import { TryImageView } from "./TryImageView";
import { TryZoom } from "./TryZoom";
import { ReplayPanel } from "./ReplayPanel";

type Json = Record<string, unknown>;

// 缩略图、面板里的图要的长边（服务缩小到不超过它）。
const THUMB_SIDE = 160;
const VIEW_SIDE = 1024;
// “改了就试跑”：停手这么久以后跑。
const AUTO_DELAY_MS = 500;

export interface TryResultSnapshot {
    result: TryResult;
    // 发起这次试跑时各算子节点的身份键，用来滤掉改名、重建或换算子后对不上的节点结果。
    nodeKeys: ReadonlyMap<string, string>;
}

interface Props {
    inputs: readonly string[]; // 工位文件里的相机名，顺序同文件
    selectedNode?: string; // 画布上只选中一个节点时传它的 ID
    recordId?: number;
    station: string;
    // 正在改的流程。
    content: Json;
    // 当前各算子节点的身份键（身份号 + 算子名）。
    nodeKeys: ReadonlyMap<string, string>;
    // 不能试跑的原因。只有工位启停会换帧，改错参数时不必重读图片列表。
    runNote: string | null;
    running: boolean;
    // 登录已失效等待重新登录：不发列帧、列样图、取图、上传、删除或试跑请求。
    authPaused?: boolean;
    // 参数或节点 ID 输入框里有还没写进流程的文字（不管合不合法）：暂停自动试跑。
    hasDraft: boolean;
    // 收到 welcome（含重连）的次数：重连后重读留帧，确认选中的帧还在。
    welcomeCount: number;
    // 新的试跑结果（带节点身份快照）；换了图、没跑起来时为 null。
    onResult?(result: TryResultSnapshot | null): void;
    // 试跑加载出错、带了节点 ID 时通知画布标红；下次成功或流程改了清掉。
    onFailedNode?(node: string | null): void;
    // 点了出错说明里的节点：选中它。
    onSelectNode(node: string): void;
    // 选的图；没选、关了面板时为 null。教字模用。
    onImage?(image: TryImage | null): void;
    // 加一就试跑一次（教完字模看效果）。
    rerun?: number;
}

// 列表里的一张图：留着的帧，或者样图。每次运行检测序号都从 1 开始，所以键里带上时间。
interface Choice {
    ref: TryImageRef;
    key: string;
    title: string;
    tooltip: string;
    sample: SampleInfo | null;
    sampleKeys?: string[]; // 多相机选样图时保留各张的编号和时间，重连后逐一核对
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
                sample: null,
            };
        }),
        ...samples.map((s): Choice => {
            const ref = { sample: s.id };
            return {
                ref,
                key: sampleKey(s),
                title: s.name === "" ? `样图 ${s.id}` : s.name,
                tooltip: `样图 ${s.name}，${s.width}×${s.height}，${s.uploaded_by} ${timeText(s.time)} 传的`,
                sample: s,
            };
        }),
    ];
}

function samplesStillHere(prev: Choice, samples: SampleInfo[]) {
    const keys = new Set(samples.map(sampleKey));
    return (prev.sampleKeys ?? [prev.key]).every((key) => keys.has(key));
}

function sampleKey(s: SampleInfo): string {
    return `${imageKey({ sample: s.id })}@${s.time}`;
}

// 缩略图：画在和它一样大的画布上，显示多大由样式定（object-fit: contain）。
function ImageCanvas(props: { image: DecodedImage | null; className: string }) {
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

// 说明里的节点 ID：点一下选中它。
function NodeLink(props: { node: string; onSelect(node: string): void; text?: string }) {
    return (
        <button type="button" className="link" onClick={() => props.onSelect(props.node)}>
            {props.text ?? props.node}
        </button>
    );
}

export function TryPanel({
    inputs,
    selectedNode,
    recordId,
    station,
    content,
    nodeKeys,
    runNote,
    running,
    authPaused = false,
    hasDraft,
    welcomeCount,
    onResult,
    onFailedNode,
    onSelectNode,
    onImage,
    rerun = 0,
}: Props) {
    const [frames, setFrames] = useState<FrameInfo[]>([]);
    // 当前工位的留帧列表至少读完过一次（成功、404 或出错）后再自动回退选样图。
    const [framesSettledFor, setFramesSettledFor] = useState<string | null>(null);
    const [samples, setSamples] = useState<SampleInfo[]>([]);
    // 留帧和样图分开读：工位还没运行过时只提示无留帧，不影响选样图；单边出错也不丢另一边。
    const [framesNote, setFramesNote] = useState<string | null>(null);
    const [framesError, setFramesError] = useState<string | null>(null);
    const [samplesError, setSamplesError] = useState<string | null>(null);
    const [thumbs, setThumbs] = useState<ReadonlyMap<string, DecodedImage>>(new Map());
    const [chosenKey, setChosenKey] = useState<string | null>(null);
    // 重连后分别核对留帧和样图：对应那一边的列表确认前暂停试跑，防止在旧底图上跑出新一轮结果。
    const [verifyingFrames, setVerifyingFrames] = useState(false);
    const [verifyingSamples, setVerifyingSamples] = useState(false);
    // 重连后选中的图已不在或读列表失败：清掉选择后不自动换图，等工程师显式重选。
    const [needReselect, setNeedReselect] = useState(false);
    const [view, setView] = useState<DecodedImage | null>(null);
    const [viewError, setViewError] = useState<string | null>(null);
    const [notice, setNotice] = useState<string | null>(null);
    const [uploading, setUploading] = useState(false);
    const [dropping, setDropping] = useState(false);
    const fileInput = useRef<HTMLInputElement>(null);
    const [auto, setAuto] = useState(false);
    const [trying, setTrying] = useState(false);
    // 结果和它是用哪一版流程跑的（去掉 ui 以后的文本和各节点身份键）：流程改过了要说明。
    const [result, setResult] = useState<{
        result: TryResult;
        sent: string;
        nodeKeys: ReadonlyMap<string, string>;
    } | null>(null);
    const [error, setError] = useState<TryError | null>(null);
    // 图上不画哪些节点的结果（按节点 ID，换图、再跑都留着）。
    const [hidden, setHidden] = useState<ReadonlySet<string>>(new Set());
    const [zoomOpen, setZoomOpen] = useState(false);
    const blocked = runNote !== null;

    const choices = useMemo(() => {
        const list = choicesOf(frames, samples);
        if (recordId !== undefined) {
            const ref = { record: recordId },
                title = "记录 #" + recordId;
            list.unshift({ ref, key: imageKey(ref), title, tooltip: title, sample: null });
        }
        return list;
    }, [frames, samples, recordId]);
    const framesSettled = framesSettledFor === station;
    const multi = inputs.length > 1;
    const [tab, setTab] = useState<string>();
    const input = multi ? (tab && inputs.includes(tab) ? tab : inputs[0]) : undefined;
    // 几台相机的工位：留帧、记录一次选一整件；样图每台相机各选一张，按相机名记着。第一次选的一张先给每台都用上。
    const [picks, setPicks] = useState(new Map<string, string>());
    const base = choices.find((c) => c.key === chosenKey) ?? null;
    const photos = choices.filter((c) => c.sample !== null);
    const selectedPhotos = inputs.map(
        (name) =>
            photos.find((c) => c.key === picks.get(name)) ?? (base?.sample ? base : photos[0]),
    );
    const chosen: Choice | null =
        multi && base?.sample
            ? {
                  ...base,
                  key: JSON.stringify(inputs.map((name, i) => [name, selectedPhotos[i]!.key])),
                  ref: {
                      samples: Object.fromEntries(
                          inputs.map((name, i) => [name, selectedPhotos[i]!.sample!.id]),
                      ),
                  },
                  title: "整件样图",
                  sampleKeys: selectedPhotos.map((c) => c!.key),
              }
            : base;
    // 传样图要等一会儿，这时候别的相机可能换了图，所以从 latest 里取现在各选了哪张。
    function choosePhoto(name: string, key: string) {
        const { chosen } = latest.current;
        setPicks(
            new Map(
                inputs.map((id, i) => [id, id === name ? key : (chosen?.sampleKeys?.[i] ?? key)]),
            ),
        );
        setTab(name);
        setNeedReselect(false);
        setNotice(null);
        setChosenKey(key);
    }
    const verifying =
        chosen === null
            ? verifyingFrames && verifyingSamples
            : "record" in chosen.ref
              ? false
              : chosen.sample === null
                ? verifyingFrames
                : verifyingSamples;
    const sent = useMemo(() => JSON.stringify(tryContent(content)), [content]);

    // 滤掉改名、删掉重建或换算子后不再匹配的节点结果，图层与画布节点结果同步清除。
    const matchedNodes = useMemo(
        () =>
            result === null ? [] : filterTryNodes(result.result.nodes, result.nodeKeys, nodeKeys),
        [result, nodeKeys],
    );

    const nodeInput = matchedNodes.find((n) => n.id === selectedNode)?.input;
    useEffect(() => {
        if (nodeInput) setTab(nodeInput);
    }, [selectedNode, nodeInput]);
    // 图上画的结果：有东西可画的节点各一层，关掉的不画。
    const layers = useMemo(
        () =>
            matchedNodes.flatMap((n) => {
                if (input !== undefined && n.input !== input) return [];
                // 多读一个判断是否达到显示上限，原始数据不截断。
                const shapes = overlayShapes(n.outputs, MAX_SHAPES + 1);
                return shapes.length === 0
                    ? []
                    : [{ id: n.id, brief: outputBrief(n.outputs), shapes }];
            }),
        [matchedNodes, input],
    );
    const { shapes, limited } = useMemo(() => {
        const shapes: Shape[] = [];
        for (const layer of layers) {
            if (hidden.has(layer.id)) continue;
            for (const shape of layer.shapes) {
                if (shapes.length === MAX_SHAPES) return { shapes, limited: true };
                shapes.push(shape);
            }
        }
        return { shapes, limited: false };
    }, [layers, hidden]);

    // 跑的时候取最新的流程、图和回调。
    const latest = useRef({
        sent,
        nodeKeys,
        chosen,
        onResult,
        onFailedNode,
        onSelectNode,
        blocked,
        verifying,
        hasDraft,
        auto,
    });
    useLayoutEffect(() => {
        latest.current = {
            sent,
            nodeKeys,
            chosen,
            onResult,
            onFailedNode,
            onSelectNode,
            blocked,
            verifying,
            hasDraft,
            auto,
        };
    });

    // 打开时、开始和停止运行、断线重连（welcome）时分开读留帧和样图；上传后只重读样图。各自只用最后一次回复。
    const frameReads = useRef(0);
    const sampleReads = useRef(0);
    const pendingFramesVerify = useRef(false);
    const pendingSamplesVerify = useRef(false);
    const clearExpiredSelection = useCallback((message: string) => {
        setNeedReselect(true);
        setChosenKey(null);
        setResult(null);
        setError(null);
        latest.current.onResult?.(null);
        latest.current.onFailedNode?.(null);
        setNotice(message);
    }, []);
    const refreshFrames = useCallback(
        async (fromReconnect = false) => {
            if (fromReconnect) {
                pendingFramesVerify.current = true;
                setVerifyingFrames(true);
            }
            const n = ++frameReads.current;
            try {
                const f = await api.frames(station);
                if (n !== frameReads.current) return;
                const wasVerifying = pendingFramesVerify.current;
                pendingFramesVerify.current = false;
                setVerifyingFrames(false);
                setFramesSettledFor(station);
                setFrames(f.frames);
                setFramesNote(null);
                setFramesError(null);
                if (wasVerifying) {
                    const prev = latest.current.chosen;
                    if (
                        prev !== null &&
                        "frame" in prev.ref &&
                        !choicesOf(f.frames, []).some((c) => c.key === prev.key)
                    ) {
                        clearExpiredSelection(
                            "重新连上服务以后，刚才选的帧已经不在了，请重新选一张图。",
                        );
                    }
                }
            } catch (e) {
                if (n !== frameReads.current) return;
                const wasVerifying = pendingFramesVerify.current;
                pendingFramesVerify.current = false;
                setVerifyingFrames(false);
                setFramesSettledFor(station);
                if (e instanceof ApiError && e.reason === "station_not_found") {
                    setFrames([]);
                    setFramesNote("这个工位还没运行过，没有留帧");
                    setFramesError(null);
                    if (
                        wasVerifying &&
                        latest.current.chosen !== null &&
                        "frame" in latest.current.chosen.ref
                    ) {
                        clearExpiredSelection(
                            "重新连上服务以后，刚才选的帧已经不在了，请重新选一张图。",
                        );
                    }
                    return;
                }
                setFramesNote(null);
                setFramesError(errorText(e));
                if (wasVerifying) {
                    setFrames([]);
                    if (latest.current.chosen !== null && "frame" in latest.current.chosen.ref) {
                        clearExpiredSelection("重新连上服务以后没读到留帧列表，请重新选一张图。");
                    }
                }
            }
        },
        [station, clearExpiredSelection],
    );
    const refreshSamples = useCallback(
        async (fromReconnect = false) => {
            if (fromReconnect) {
                pendingSamplesVerify.current = true;
                setVerifyingSamples(true);
            }
            const n = ++sampleReads.current;
            try {
                const s = await api.samples();
                if (n !== sampleReads.current) return;
                const wasVerifying = pendingSamplesVerify.current;
                pendingSamplesVerify.current = false;
                setVerifyingSamples(false);
                setSamples(s.samples);
                setSamplesError(null);
                if (wasVerifying || latest.current.chosen?.sampleKeys) {
                    const prev = latest.current.chosen;
                    if (
                        prev !== null &&
                        prev.sample !== null &&
                        !samplesStillHere(prev, s.samples)
                    ) {
                        clearExpiredSelection(
                            wasVerifying
                                ? "重新连上服务以后，刚才选的样图已经不在了，请重新选一张图。"
                                : "选中的样图已经不在了，请重新选择整件样图。",
                        );
                    }
                }
            } catch (e) {
                if (n !== sampleReads.current) return;
                const wasVerifying = pendingSamplesVerify.current;
                pendingSamplesVerify.current = false;
                setVerifyingSamples(false);
                setSamplesError(errorText(e));
                if (wasVerifying) {
                    setSamples([]);
                    if (latest.current.chosen !== null && latest.current.chosen.sample !== null) {
                        clearExpiredSelection("重新连上服务以后没读到样图列表，请重新选一张图。");
                    }
                }
            }
        },
        [clearExpiredSelection],
    );
    const refresh = useCallback(
        (fromReconnect = false) => {
            void refreshFrames(fromReconnect);
            void refreshSamples(fromReconnect);
        },
        [refreshFrames, refreshSamples],
    );
    const seenWelcome = useRef(welcomeCount);
    useLayoutEffect(() => {
        if (authPaused) return;
        const reconnected = welcomeCount !== seenWelcome.current;
        seenWelcome.current = welcomeCount;
        void refresh(reconnected);
    }, [refresh, running, welcomeCount, authPaused]);

    // 没选或者选的没了：选最新的一帧，没有帧时选最新的样图；
    // 留帧列表第一次读完（成功、404 或出错）之前不自动选样图，避免 /samples 先回来时抢走默认选最新帧；
    // 重连失效后等用户重选。
    useEffect(() => {
        if (needReselect) return;
        if (chosenKey !== null && choices.some((c) => c.key === chosenKey)) return;
        const first = choices[0];
        if (first === undefined) {
            setChosenKey(null);
            return;
        }
        if (first.sample !== null && !framesSettled) return;
        setChosenKey(first.key);
    }, [choices, chosenKey, framesSettled, needReselect]);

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
        if (authPaused) return;
        for (const c of choices) {
            if (requested.current.has(c.key)) continue;
            requested.current.add(c.key);
            loadTryImage(station, c.ref, THUMB_SIDE).then(
                (image) => {
                    if (requested.current.has(c.key))
                        setThumbs((m) => new Map(m).set(c.key, image));
                },
                () => requested.current.delete(c.key),
            );
        }
    }, [choices, station, authPaused]);

    const authPausedRef = useRef(authPaused);
    authPausedRef.current = authPaused;
    useEffect(() => {
        if (authPaused) setZoomOpen(false);
    }, [authPaused]);

    // 选的图：取大一点的显示，换了图结果就不算了，放大看的也关掉。
    const chosenRef = chosen?.ref ?? null;
    useEffect(() => {
        setResult(null);
        setError(null);
        latest.current.onResult?.(null);
        latest.current.onFailedNode?.(null);
        lastAutoTarget.current = null;
    }, [chosen?.key, station, refresh, recordId === undefined ? 0 : welcomeCount]);
    // 换页签只换底图，不清空整件的结果，也不触发自动试跑。
    useLayoutEffect(() => {
        setView(null);
        setViewError(null);
        setZoomOpen(false);
        if (chosenRef === null || authPausedRef.current) return;
        let cancelled = false;
        loadTryImage(station, chosenRef, VIEW_SIDE, input).then(
            (image) => {
                if (!cancelled) setView(image);
            },
            (e: unknown) => {
                if (cancelled) return;
                if (!isGone(e)) {
                    setViewError(
                        e instanceof ApiError && e.reason === "input_not_found"
                            ? tryErrorOf(e).text
                            : "取图出错：" + errorText(e),
                    );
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
    }, [chosen?.key, input, station, refresh, recordId === undefined ? 0 : welcomeCount]);

    // 放大看时按长边不超过 maxSide 再取一次选的图。
    const loadChosen = useCallback(
        (maxSide: number) => {
            const c = latest.current.chosen;
            return c === null
                ? Promise.reject(new Error("没有选图"))
                : loadTryImage(station, c.ref, maxSide, input);
        },
        [station, input],
    );

    const busy = useRef(false);
    const again = useRef(false);
    const revision = useRef(0);
    const timer = useRef<number | undefined>(undefined);
    // 最近一次已经跑完的（图 + 流程）键：按 Esc、失焦或重连核对通过后不会对同一内容重复自动试跑。
    const lastAutoTarget = useRef<string | null>(null);
    useLayoutEffect(() => {
        if (!auto || running) lastAutoTarget.current = null;
    }, [auto, running]);
    // 流程改了以后清掉上一次试跑加载出错的节点标红。
    useEffect(() => {
        latest.current.onFailedNode?.(null);
    }, [sent]);
    // 关面板、换图、改流程、开始运行或重连核对留帧后，旧回复（包括错误）不能再改画布。
    // 即使又选回同一张图，旧回复也不能当作新一次试跑的结果。
    useLayoutEffect(() => {
        return () => {
            revision.current++;
        };
    }, [station, chosen?.key, sent, blocked, verifying]);

    // 试跑（manual：点按钮跑的，加载出错能对应到节点时选中它；reload：不用服务留着的流程，重新加载）。
    const run = useCallback(
        async (manual: boolean, reload = false) => {
            if (manual) clearTimeout(timer.current);
            if (busy.current) {
                if (!manual) again.current = true;
                return;
            }
            busy.current = true;
            setTrying(true);
            let first = true;
            try {
                do {
                    again.current = false;
                    const { sent, nodeKeys, chosen, blocked, verifying, hasDraft, auto } =
                        latest.current;
                    // 排队的都是自动试跑，不能沿用上一次手动请求的选中、重新加载选项。
                    const byHand = first && manual;
                    if (
                        chosen === null ||
                        blocked ||
                        verifying ||
                        (!byHand && (!auto || hasDraft))
                    ) {
                        break;
                    }
                    const target = `${chosen.key}\n${sent}`;
                    const version = revision.current;
                    first = false;
                    try {
                        const r = await api.tryFlow(station, {
                            content: JSON.parse(sent) as unknown,
                            image: chosen.ref,
                            ...(byHand && reload ? { reload: true } : {}),
                        });
                        if (version !== revision.current || again.current) continue;
                        lastAutoTarget.current = target;
                        setResult({ result: r, sent, nodeKeys });
                        setError(null);
                        latest.current.onFailedNode?.(null);
                        latest.current.onResult?.({ result: r, nodeKeys });
                    } catch (e) {
                        if (version !== revision.current || again.current) continue;
                        if (e instanceof ApiError && isTokenRejected(e)) break;
                        // 没连上服务（status === 0 或非 ApiError）不记入已完成目标，重连核对通过后自动补跑；
                        // 服务明确返回错误时照旧记，免得同一个错误反复发请求。
                        if (e instanceof ApiError && e.status > 0) lastAutoTarget.current = target;
                        const failure = tryErrorOf(e);
                        setResult(null);
                        setError(failure);
                        latest.current.onResult?.(null);
                        latest.current.onFailedNode?.(failure.node);
                        if (byHand && failure.node !== null)
                            latest.current.onSelectNode(failure.node);
                    }
                } while (again.current);
            } finally {
                busy.current = false;
                setTrying(false);
            }
        },
        [station],
    );

    const seenRerun = useRef(rerun);
    useEffect(() => {
        if (seenRerun.current === rerun) return;
        seenRerun.current = rerun;
        void run(true);
    }, [rerun, run]);

    // 告诉外面选了哪张图；重连后还没核对完时先不给。
    const reportImage = useRef(onImage);
    reportImage.current = onImage;
    useEffect(() => {
        reportImage.current?.(
            chosen === null || verifying ? null : { ref: chosen.ref, title: chosen.title, multi },
        );
        // chosen 每次渲染都是新对象，按键比较。
    }, [chosen?.key, verifying, multi]);
    useEffect(() => () => reportImage.current?.(null), []);

    // 改了就试跑：流程（去掉 ui）或者图变了，停手半秒以后跑；刚打开、停止运行时也跑一次。
    // 输入框里有没写进流程的文字（不管合不合法）或重连核对留帧期间不发请求。
    useLayoutEffect(() => {
        if (!auto || blocked || verifying || hasDraft || chosen === null) return;
        const target = `${chosen.key}\n${sent}`;
        if (lastAutoTarget.current === target) return;
        timer.current = window.setTimeout(() => void run(false), AUTO_DELAY_MS);
        return () => {
            clearTimeout(timer.current);
            again.current = false;
        };
    }, [auto, blocked, verifying, hasDraft, chosen?.key, sent, run]);

    // 文件拖到面板外面松开时，浏览器会打开这个文件（离开界面）：没人接的挡掉。
    useEffect(() => {
        function block(e: DragEvent) {
            const data = e.dataTransfer;
            if (e.defaultPrevented || data === null || !data.types.includes("Files")) return;
            e.preventDefault();
            data.dropEffect = "none";
        }
        window.addEventListener("dragover", block);
        window.addEventListener("drop", block);
        return () => {
            window.removeEventListener("dragover", block);
            window.removeEventListener("drop", block);
        };
    }, []);

    async function upload(files: readonly File[]) {
        if (authPaused) return;
        setNotice(null);
        for (const file of files) {
            const problem = sampleFileProblem(file);
            if (problem !== null) {
                setNotice(problem);
                continue;
            }
            setUploading(true);
            try {
                const sample = await api.uploadSample(file, sampleName(file.name));
                setSamples((list) => [sample, ...list.filter((s) => s.id !== sample.id)]);
                setNeedReselect(false);
                if (input) choosePhoto(input, sampleKey(sample));
                else setChosenKey(sampleKey(sample));
            } catch (e) {
                setNotice(uploadErrorOf(e, file.name));
            } finally {
                setUploading(false);
            }
        }
        // 样图多了服务会丢掉最早的，重新读一遍样图列表。
        void refreshSamples(false);
    }

    async function remove(sample: SampleInfo, title: string) {
        if (authPaused) return;
        setNotice(null);
        try {
            await api.deleteSample(sample.id);
            if (latest.current.chosen?.sampleKeys?.includes(sampleKey(sample))) {
                clearExpiredSelection("选中的一张样图已删除，请重新选择整件样图。");
            }
            setSamples((list) => list.filter((s) => s.id !== sample.id));
        } catch (e) {
            setNotice(`删样图 ${title} 出错：${errorText(e)}`);
        }
    }

    const hasFiles = (e: React.DragEvent) => e.dataTransfer.types.includes("Files");
    const shown = result?.result ?? null;
    const rawFailed = shown?.error ?? null;
    const failed =
        rawFailed !== null &&
        rawFailed.node !== undefined &&
        result !== null &&
        nodeKeys.get(rawFailed.node) !== result.nodeKeys.get(rawFailed.node)
            ? null
            : rawFailed;
    let status: React.ReactNode = null;
    if (trying) {
        status = (
            <p className="try-status" role="status" data-testid="try-status">
                正在试跑…
            </p>
        );
    } else if (shown !== null) {
        const stale = result?.sent !== sent;
        status = (
            <p className="try-status" role="status" data-testid="try-status">
                跑完了：流程跑了 {formatFixed(shown.total_ms)} ms，
                {shown.reused ? (
                    <>
                        用的是上次加载好的流程（模板图、模型换过了就{" "}
                        <button
                            type="button"
                            className="link"
                            disabled={blocked || verifying}
                            onClick={() => void run(true, true)}
                            data-testid="try-reload"
                        >
                            重新加载再跑
                        </button>
                        ）。
                    </>
                ) : (
                    `加载流程用了 ${formatFixed(shown.load_ms)} ms。`
                )}
                {stale && "流程改过了，这是改之前的结果。"}
            </p>
        );
    }

    // 图上画哪些节点的结果：面板里和放大看的窗口里各一份，开关是同一套。
    const layerToggles =
        layers.length === 0 ? null : (
            <div
                className="try-layers"
                role="group"
                aria-label="图上画哪些节点的结果"
                data-testid="try-layers"
            >
                <span>图上画：</span>
                {layers.map((l) => (
                    <label key={l.id} title={`节点 ${l.id}：${l.brief}`}>
                        <input
                            type="checkbox"
                            checked={!hidden.has(l.id)}
                            onChange={(e) => {
                                const on = e.target.checked;
                                setHidden((h) => {
                                    const next = new Set(h);
                                    if (on) next.delete(l.id);
                                    else next.add(l.id);
                                    return next;
                                });
                            }}
                        />
                        {l.id}
                    </label>
                ))}
                {limited && (
                    <span role="status">
                        仅显示前 {MAX_SHAPES} 个图形，可关闭部分节点或查看原始数据。
                    </span>
                )}
            </div>
        );

    const listErrors = [
        framesError === null ? null : `读留帧出错：${framesError}`,
        samplesError === null ? null : `读样图出错：${samplesError}`,
    ].filter((s): s is string => s !== null);

    return (
        <section
            className={dropping ? "try-panel dropping" : "try-panel"}
            aria-label="试跑"
            data-testid="try-panel"
            onDragOver={(e) => {
                if (!hasFiles(e)) return;
                e.preventDefault();
                e.dataTransfer.dropEffect = "copy";
                setDropping(true);
            }}
            onDragLeave={(e) => {
                if (!e.currentTarget.contains(e.relatedTarget as Node | null)) setDropping(false);
            }}
            onDrop={(e) => {
                if (!hasFiles(e)) return;
                e.preventDefault();
                setDropping(false);
                void upload([...e.dataTransfer.files]);
            }}
        >
            {!authPaused && (
                <ReplayPanel
                    station={station}
                    sent={sent}
                    blocked={blocked || hasDraft || trying}
                />
            )}
            <div className="try-bar">
                <button
                    type="button"
                    className="primary"
                    disabled={blocked || verifying || chosen === null || trying}
                    title={
                        runNote ??
                        (verifying
                            ? "正在重新确认留帧列表…"
                            : chosen === null
                              ? "先选一张图"
                              : undefined)
                    }
                    onClick={() => void run(true)}
                    data-testid="try-run"
                >
                    {trying ? "正在试跑…" : "试跑"}
                </button>
                <label className="try-auto" title="改了流程、换了图，停手半秒以后自动试跑">
                    <input
                        type="checkbox"
                        checked={auto}
                        onChange={(e) => setAuto(e.target.checked)}
                        data-testid="try-auto"
                    />
                    改了就试跑
                </label>
                <button
                    type="button"
                    disabled={uploading || authPaused}
                    title="也可以把图片文件拖到这个面板上"
                    onClick={() => fileInput.current?.click()}
                    data-testid="try-upload"
                >
                    {uploading ? "正在上传…" : "上传样图…"}
                </button>
                <input
                    ref={fileInput}
                    type="file"
                    accept=".png,.jpg,.jpeg,.bmp,.pgm,.ppm,image/png,image/jpeg,image/bmp"
                    multiple
                    hidden
                    onChange={(e) => {
                        const files = [...(e.target.files ?? [])];
                        e.target.value = "";
                        void upload(files);
                    }}
                    data-testid="try-file"
                />
            </div>
            {framesNote !== null && (
                <p className="try-frames-note" role="status" data-testid="try-frames-note">
                    {framesNote}
                </p>
            )}
            {choices.length === 0 ? (
                <p className="try-empty" data-testid="try-empty">
                    还没有能试跑的图：运行几件留下帧，或者把图片文件拖到这里传成样图。
                </p>
            ) : (
                <ul className="try-choices" data-testid="try-choices">
                    {choices.map((c) => (
                        <li key={c.key}>
                            <button
                                type="button"
                                className="try-choice"
                                disabled={authPaused}
                                aria-pressed={
                                    input && c.sample && base?.sample
                                        ? selectedPhotos[inputs.indexOf(input)]?.key === c.key
                                        : c.key === chosenKey
                                }
                                title={c.tooltip}
                                onClick={() => {
                                    setNeedReselect(false);
                                    setNotice(null);
                                    if (input && c.sample) choosePhoto(input, c.key);
                                    else setChosenKey(c.key);
                                }}
                                data-key={c.key}
                            >
                                <ImageCanvas
                                    image={thumbs.get(c.key) ?? null}
                                    className="try-thumb"
                                />
                                <span className="try-choice-name">{c.title}</span>
                            </button>
                            {c.sample !== null && (
                                <button
                                    type="button"
                                    className="try-remove"
                                    disabled={authPaused}
                                    aria-label={`删掉样图 ${c.title}`}
                                    title={`删掉样图 ${c.title}`}
                                    onClick={() => {
                                        if (c.sample !== null) void remove(c.sample, c.title);
                                    }}
                                >
                                    ×
                                </button>
                            )}
                        </li>
                    ))}
                </ul>
            )}
            {multi && (
                <div className="camera-samples">
                    {inputs.map((name, i) => (
                        <label key={name}>
                            {name} 样图
                            <select
                                disabled={authPaused || photos.length === 0}
                                value={base?.sample ? selectedPhotos[i]?.key : ""}
                                onChange={(e) => choosePhoto(name, e.target.value)}
                            >
                                <option value="" disabled>
                                    {photos.length ? "选样图" : "请先上传样图"}
                                </option>
                                {photos.map((c) => (
                                    <option key={c.key} value={c.key}>
                                        {c.title}
                                    </option>
                                ))}
                            </select>
                        </label>
                    ))}
                </div>
            )}
            {listErrors.length > 0 && (
                <p className="error" data-testid="try-list-error">
                    {listErrors.join("；")}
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
            {status}
            {failed !== null && (
                <p className="error" data-testid="try-failed">
                    {failed.node === undefined ? (
                        "出错："
                    ) : (
                        <>
                            节点 <NodeLink node={failed.node} onSelect={onSelectNode} /> 出错：
                        </>
                    )}
                    {failed.message}
                </p>
            )}
            {error !== null && (
                <div className="try-error" role="alert" data-testid="try-error">
                    <p>
                        {error.text}
                        {error.node !== null && (
                            <>
                                {" "}
                                <NodeLink node={error.node} onSelect={onSelectNode} text="选中它" />
                            </>
                        )}
                    </p>
                    {error.detail !== null && <code>{error.detail}</code>}
                </div>
            )}
            <CameraTabs inputs={inputs} current={input} select={setTab} />
            {layerToggles}
            <TryImageView image={view} shapes={shapes} onZoom={() => setZoomOpen(true)} />
            {dropping && <div className="try-drop">松开鼠标，把图片传成样图</div>}
            {zoomOpen && view !== null && chosen !== null && (
                <TryZoom
                    key={chosen.key}
                    title={chosen.title}
                    image={view}
                    load={loadChosen}
                    shapes={shapes}
                    onClose={() => setZoomOpen(false)}
                >
                    {layerToggles}
                </TryZoom>
            )}
        </section>
    );
}
