// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { useEffect, useRef, useState } from "react";
import { api, getToken } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { ReplayRow, RecordDetail } from "../api/types";
import { differences, publishReplay, useReplay } from "../flow/replay";
import { outputBrief } from "../flow/tryRun";
import type { DecodedImage } from "../live/oiim";
import { overlayShapes } from "../live/overlay";
import { checks, stamp } from "../recordControls";
import { recordQuery } from "../records";
import { OUTCOME_TEXT as labels } from "../text";
import { CameraTabs } from "./CameraTabs";
import { cameraOutputs } from "../live/previewStore";
import { TryImageView } from "./TryImageView";
import { RawOutput } from "./TryOutputs";
import { TryZoom } from "./TryZoom";

const states = {
    running: "正在重跑",
    done: "重跑完成",
    cancelled: "重跑已取消",
    failed: "重跑失败",
};
function problem(e: unknown) {
    if (!(e instanceof ApiError)) return "连接失败，请检查网络。";
    if (e.reason === "running") return "先停止运行。";
    if (e.reason === "busy") return "正在试跑、重跑或者做显卡检查。";
    if (e.status === 503) return "记录库不能用。";
    if (e.reason === "replay_not_found") return "服务重启过，结果没了。";
    return describeError(e);
}

interface Props {
    station: string;
    sent?: string;
    review?: boolean;
    blocked?: boolean;
}

export function ReplayPanel({ station, sent, blocked, review }: Props) {
    const latest = useReplay(),
        run = latest?.station === station ? latest : undefined;
    const [open, setOpen] = useState(!sent || !!run);
    const [outcome, setOutcome] = useState(["fail", "error"]);
    const [when, setWhen] = useState("今天"),
        [from, setFrom] = useState(""),
        [to, setTo] = useState("");
    const [limit, setLimit] = useState("100");
    const [pending, setPending] = useState(false),
        [error, setError] = useState("");
    const active = run?.state === "running";
    const bad = when === "自定义" && ((!from && !to) || (from && to && from >= to));

    // 三秒没有进度推送就补查，收到终态立即取结果。迟到的响应不能盖掉新的推送。
    useEffect(() => {
        if (!run || (!active && run.results)) return;
        let disposed = false;
        const poll = async () => {
            try {
                const { replay } = await api.replay(run);
                if (!disposed) {
                    setError("");
                    publishReplay(replay);
                }
            } catch (e) {
                if (disposed) return;
                setError(problem(e));
                if (e instanceof ApiError && e.status === 404) publishReplay(undefined);
                else timer = setTimeout(poll, 1500);
            }
        };
        let timer = setTimeout(poll, active ? 3000 : 0);
        return () => {
            disposed = true;
            clearTimeout(timer);
        };
    }, [run, active]);

    async function submit() {
        const token = getToken();
        setError("");
        setPending(true);
        try {
            if (active) await api.cancelReplay(run);
            else if (sent) {
                const range = Object.fromEntries(recordQuery(when, [], [], from, to));
                const { replay } = await api.startReplay(station, JSON.parse(sent), {
                    ...range,
                    outcome,
                    limit: Number(limit),
                });
                if (token === getToken()) publishReplay(replay, sent, latest);
            }
        } catch (e) {
            setError(problem(e));
        } finally {
            setPending(false);
        }
    }
    const n = Number(limit);
    const invalid = !!bad || !outcome.length || !Number.isInteger(n) || n < 1 || n > 1000;
    const snapshot = sent || review ? run?.sent : undefined;
    const toggle = sent && (
        <button type="button" aria-expanded={open} onClick={() => setOpen(!open)}>
            用记录重跑
        </button>
    );
    if (!open) return toggle;
    return (
        <div className="replay">
            {toggle}
            {sent && !active && (
                <div className="record-filters">
                    {checks(labels, outcome, setOutcome)}
                    <select
                        aria-label="重跑时间段"
                        value={when}
                        onChange={(e) => setWhen(e.target.value)}
                    >
                        {["今天", "昨天", "最近 7 天", "全部", "自定义"].map((v) => (
                            <option key={v}>{v}</option>
                        ))}
                    </select>
                    {when === "自定义" && (
                        <>
                            <input
                                aria-label="开始时间"
                                type="datetime-local"
                                value={from}
                                onChange={(e) => setFrom(e.target.value)}
                            />
                            <input
                                aria-label="结束时间"
                                type="datetime-local"
                                value={to}
                                onChange={(e) => setTo(e.target.value)}
                            />
                            {bad && <span>请填写有效的时间段</span>}
                        </>
                    )}
                    <label>
                        件数{" "}
                        <input
                            aria-label="重跑件数"
                            type="number"
                            min={1}
                            max={1000}
                            value={limit}
                            onChange={(e) => setLimit(e.target.value)}
                        />
                    </label>
                    <button
                        type="button"
                        className="primary"
                        onClick={submit}
                        disabled={blocked || pending || invalid}
                    >
                        开始重跑
                    </button>
                </div>
            )}
            {error && <p className="error">{error}</p>}
            {run ? (
                <div key={run.started_at + ":" + run.id}>
                    <div className="try-bar">
                        <strong>{states[run.state]}</strong> {run.done} / {run.total} 件
                        {active && (sent || review) && (
                            <button type="button" disabled={pending} onClick={submit}>
                                取消
                            </button>
                        )}
                    </div>
                    <progress aria-label="重跑进度" max={run.total || 1} value={run.done} />
                    <p>
                        判定变化 {run.changed} 件 · 出错 {run.errors} 件 · 跳过 {run.skipped} 件
                    </p>
                    {run.error && <p className="error">{run.error.message}</p>}
                    {!active && run.results && (
                        <div className="replay-list">
                            {differences(run.results).map((row) => (
                                <Row
                                    key={row.record}
                                    row={row}
                                    station={station}
                                    sent={snapshot}
                                    blocked={blocked}
                                />
                            ))}
                        </div>
                    )}
                </div>
            ) : (
                !sent && !error && <p>暂未收到这个工位的重跑进度。</p>
            )}
        </div>
    );
}

type Pair = [RecordDetail, DecodedImage, Pick<RecordDetail, "outputs" | "error">];

// 重跑结果只有编号，按可见范围补记录时间，避免一次发出上千个请求。
function Row({ row, station, sent, blocked }: Props & { row: ReplayRow }) {
    const host = useRef<HTMLDivElement>(null);
    const [time, setTime] = useState("");
    const [error, setError] = useState("");
    const [busy, setBusy] = useState(false);
    const [pair, setPair] = useState<Pair>();
    const id = row.record;
    useEffect(() => {
        const observer = new IntersectionObserver(([entry]) => {
            if (!entry?.isIntersecting) return;
            observer.disconnect();
            void api.record(id).then(
                ({ record }) => setTime(stamp(record.time)),
                (e) => setTime(problem(e)),
            );
        });
        observer.observe(host.current!);
        return () => observer.disconnect();
    }, [id]);
    async function compare() {
        if (!sent) return;
        setBusy(true);
        setError("");
        try {
            const content = JSON.parse(sent) as { outputs?: string[] };
            const [{ record }, image, result] = await Promise.all([
                api.record(id),
                api.recordImage(id, 1024),
                api.tryFlow(station, { content, image: { record: id } }),
            ]);
            // 同流程输出规则，没写 outputs 时取全部，空数组则没有输出。
            const keys = Array.isArray(content.outputs) ? new Set(content.outputs) : null;
            const outputs: RecordDetail["outputs"] = {};
            for (const node of result.nodes)
                for (const [name, value] of Object.entries(node.outputs)) {
                    const key = node.id + "." + name;
                    if (!keys || keys.has(key))
                        outputs[key] =
                            node.input === undefined ? value : { ...value, input: node.input };
                }
            setPair([record, image, { outputs, error: result.error }]);
        } catch (e) {
            setError(problem(e));
        } finally {
            setBusy(false);
        }
    }
    const verdict = labels[row.before] + " → " + labels[row.after];
    return (
        <div ref={host}>
            <time>
                #{id} · {time}
            </time>
            {sent ? (
                <button onClick={compare} disabled={busy || blocked}>
                    {verdict}
                </button>
            ) : (
                <span>{verdict}</span>
            )}
            {row.error && <p className="error">{row.error.message}</p>}
            {error && <p className="error">{error}</p>}
            {pair && <Compare pair={pair} close={() => setPair(undefined)} />}
        </div>
    );
}

function Compare({ pair, close }: { pair: Pair; close: () => void }) {
    const [record, primary, after] = pair;
    const [input, select] = useState(record.images?.[0]?.input);
    const [image, setImage] = useState<DecodedImage | null>(primary);
    const [problemText, setProblem] = useState("");
    useEffect(() => {
        let active = true;
        setProblem("");
        if (input === record.images?.[0]?.input) setImage(primary);
        else
            void api.recordImage(record.id, 1024, input).then(
                (data) => {
                    if (active) setImage(data);
                },
                (e) => {
                    if (active) setProblem(problem(e));
                },
            );
        return () => {
            active = false;
        };
    }, [record, primary, input]);
    const modal = useRef<HTMLDialogElement>(null);
    useEffect(() => {
        modal.current?.showModal();
    }, []);
    const [zoom, setZoom] = useState<number>();
    const sides = [
        { title: "改之前", outputs: record.outputs, error: record.error },
        { title: "改之后", ...after },
    ];
    return (
        <dialog ref={modal} aria-label="重跑对比" className="replay-compare" onClose={close}>
            <div className="try-bar">
                <strong>重跑对比 · #{record.id}</strong>
                <button onClick={close}>关闭</button>
            </div>
            <CameraTabs
                inputs={record.images?.map((i) => i.input) ?? []}
                current={input}
                select={(name) => {
                    if (input !== name) {
                        setImage(null);
                        select(name);
                        setZoom(undefined);
                    }
                }}
            />
            {problemText && <p className="error">{problemText}</p>}
            <div className="replay-pair">
                {sides.map(({ title, outputs, error }, i) => {
                    const shapes = overlayShapes(cameraOutputs(outputs, input));
                    return (
                        <section className="try-outputs" key={title}>
                            <h4>{title}</h4>
                            <TryImageView image={image} shapes={shapes} onZoom={() => setZoom(i)} />
                            {image && zoom === i && (
                                <TryZoom
                                    title={title}
                                    image={image}
                                    shapes={shapes}
                                    load={(side) => api.recordImage(record.id, side, input)}
                                    onClose={() => setZoom(undefined)}
                                />
                            )}
                            {error && <p className="error">{error.message}</p>}
                            {Object.entries(outputs).map(([key, out]) => (
                                <div key={key}>
                                    <code>{key}</code> {outputBrief({ [key]: out }, 20)}
                                    <RawOutput out={out} />
                                </div>
                            ))}
                        </section>
                    );
                })}
            </div>
        </dialog>
    );
}
