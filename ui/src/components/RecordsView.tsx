// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { RecordDetail, RecordSummary } from "../api/types";
import { stationIds } from "../flow/flowFile";
import { outputBrief } from "../flow/tryRun";
import type { DecodedImage } from "../live/oiim";
import { overlayShapes } from "../live/overlay";
import { checks, stamp } from "../recordControls";
import { appendUnique, recordQuery } from "../records";
import { OUTCOME_TEXT, formatFixed } from "../text";
import { CameraTabs } from "./CameraTabs";
import { LatencyLabel } from "./LatencyLabel";
import { cameraOutputs } from "../live/previewStore";
import { TryImageView } from "./TryImageView";
import { RawOutput } from "./TryOutputs";
import { TryZoom } from "./TryZoom";
import "../records.css";

const VERDICTS = { pass: "通过", fail: "不通过", none: "无判定", error: "出错" };
const message = (e: unknown) => (e instanceof ApiError ? describeError(e) : "读取记录失败");
const unavailable = (e: unknown) => e instanceof ApiError && e.reason === "records_unavailable";

interface Actions {
    onTry?: (row: RecordDetail) => void;
}
export function RecordsView({ onTry }: Actions) {
    const [when, setWhen] = useState("今天");
    const [from, setFrom] = useState(""),
        [to, setTo] = useState("");
    const [stations, setStations] = useState<string[]>([]),
        [outcomes, setOutcomes] = useState<string[]>([]);
    // 输入框里的工件编号，和按回车、离开输入框以后真正拿去查的。
    const [partText, setPartText] = useState(""),
        [part, setPart] = useState("");
    const [ids, setIds] = useState<string[]>([]);
    const [refresh, reload] = useState(0);
    const [offline, setOffline] = useState(false);
    useEffect(() => {
        void api
            .stationFile()
            .then((f) => setIds(f.problem ? [] : stationIds(f.content)))
            .catch(() => setIds([]));
    }, []);
    const badRange = when === "自定义" && from && to && from >= to;
    const query = recordQuery(when, stations, outcomes, from, to, part).toString();
    const retry = () => {
        setOffline(false);
        reload(refresh + 1);
    };
    if (offline)
        return (
            <p className="error">
                <span>记录库打不开，检测照常运行，请看服务日志</span>{" "}
                <button onClick={retry}>刷新</button>
            </p>
        );
    return (
        <section className="records">
            <div className="record-filters">
                <strong>运行记录</strong>
                <select
                    aria-label="时间范围"
                    value={when}
                    onChange={(e) => setWhen(e.target.value)}
                >
                    {["今天", "昨天", "最近 7 天", "全部", "自定义"].map((t) => (
                        <option key={t}>{t}</option>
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
                        至
                        <input
                            aria-label="结束时间"
                            type="datetime-local"
                            value={to}
                            onChange={(e) => setTo(e.target.value)}
                        />
                    </>
                )}
                {ids.length > 0 && (
                    <div>
                        工位{" "}
                        {checks(
                            Object.fromEntries(ids.map((id) => [id, id])),
                            stations,
                            setStations,
                        )}
                    </div>
                )}
                <div>判定 {checks(VERDICTS, outcomes, setOutcomes)}</div>
                <div>
                    <input
                        aria-label="工件编号"
                        placeholder="工件编号，回车查找"
                        type="search"
                        maxLength={128}
                        value={partText}
                        onChange={(e) => {
                            setPartText(e.target.value);
                            if (e.target.value === "") setPart("");
                        }}
                        onKeyDown={(e) => {
                            if (e.key === "Enter") setPart(partText.trim());
                        }}
                        onBlur={() => setPart(partText.trim())}
                    />
                </div>
                <button onClick={retry}>刷新</button>
            </div>
            {badRange ? (
                <p className="error">结束时间要晚于开始时间</p>
            ) : (
                <Results
                    key={refresh + ":" + query}
                    query={query}
                    empty={
                        part !== "" && when !== "全部"
                            ? `${when === "自定义" ? "这段时间里" : when}没有这个编号，时间范围改成“全部”再找`
                            : "没有符合条件的记录"
                    }
                    onOffline={setOffline}
                    onTry={onTry}
                />
            )}
        </section>
    );
}

type Offline = (v: boolean) => void;

// 每组条件单独挂载，翻页只追加，切换条件或刷新时丢弃旧请求。
function Results({
    query,
    empty,
    onOffline,
    onTry,
}: Actions & { query: string; empty: string; onOffline: Offline }) {
    const [rows, setRows] = useState<RecordSummary[]>([]);
    const [selected, select] = useState<number>();
    const [error, setError] = useState("");
    const [more, setMore] = useState(true);
    const end = useRef<HTMLDivElement>(null);
    useEffect(() => {
        let active = true,
            busy = false;
        const observer = new IntersectionObserver(([entry]) => {
            if (!entry?.isIntersecting || busy) return;
            busy = true;
            const p = new URLSearchParams(query);
            const last = rows.at(-1);
            if (last) p.set("before", String(last.id));
            void api.records(p).then(
                (page) => {
                    if (!active) return;
                    setRows(appendUnique(rows, page.records));
                    setMore(page.more);
                },
                (e) => {
                    if (!active) return;
                    if (unavailable(e)) onOffline(true);
                    else setError(message(e));
                },
            );
        });
        if (more && end.current) observer.observe(end.current);
        return () => {
            active = false;
            observer.disconnect();
        };
    }, [query, rows, more, onOffline]);
    return (
        <div className="record-results">
            <div className="record-list">
                <div className="record-row">
                    <span>时间</span>
                    <span>工位</span>
                    <span>工件编号</span>
                    <span>序号</span>
                    <span>判定</span>
                    <span>流程耗时</span>
                    <span>原图</span>
                </div>
                {rows.map((r) => (
                    <button
                        className="record-row"
                        key={r.id}
                        data-record={r.id}
                        onClick={() => select(r.id)}
                        aria-pressed={selected === r.id}
                    >
                        <time title={r.time}>{stamp(r.time)}</time>
                        <span>{r.station}</span>
                        <span className="part" title={r.part_id ?? undefined}>
                            {r.part_id ?? "—"}
                        </span>
                        <span>{r.seq}</span>
                        <b className={r.outcome}>{OUTCOME_TEXT[r.outcome]}</b>
                        <span>{formatFixed(r.flow_ms)} ms</span>
                        <span>{r.image ? "有" : "无"}</span>
                    </button>
                ))}
                <div className="placeholder" ref={end}>
                    {error || (more ? "正在读取…" : rows.length ? "已全部加载" : empty)}
                </div>
            </div>
            {selected === undefined ? (
                <p className="placeholder">选择一件查看详情</p>
            ) : (
                <Detail key={selected} id={selected} onOffline={onOffline} onTry={onTry} />
            )}
        </div>
    );
}

function Detail({ id, onOffline, onTry }: Actions & { id: number; onOffline: Offline }) {
    const [detail, setDetail] = useState<RecordDetail>();
    const [image, setImage] = useState<DecodedImage>();
    const [zoom, setZoom] = useState(false);
    const [selected, setSelected] = useState<string>();
    const input = selected ?? detail?.images?.[0]?.input;
    const loadImage = useCallback((side: number) => api.recordImage(id, side, input), [id, input]);
    const [error, setError] = useState("");
    useEffect(() => {
        let active = true;
        void api
            .record(id)
            .then(({ record }) => {
                if (active) setDetail(record);
            })
            .catch((e) => {
                if (!active) return;
                if (unavailable(e)) onOffline(true);
                else setError(message(e));
            });
        return () => {
            active = false;
        };
    }, [id, onOffline]);
    useEffect(() => {
        if (!detail?.image) return;
        let active = true;
        void loadImage(1024).then(
            (data) => {
                if (active) setImage(data);
            },
            (e) => {
                if (!active) return;
                if (unavailable(e)) onOffline(true);
                else setError(message(e));
            },
        );
        return () => {
            active = false;
        };
    }, [detail, loadImage, onOffline]);
    if (!detail) return <p className="placeholder">{error || "正在读取…"}</p>;
    const shapes = overlayShapes(cameraOutputs(detail.outputs, input));
    return (
        <article className="record-detail">
            <strong>
                {detail.station} · 第 {detail.seq} 件 · {OUTCOME_TEXT[detail.outcome]}
            </strong>
            <div>
                {stamp(detail.time)} · 记录 #{id}
            </div>
            {detail.part_id !== null && <div>工件编号 {detail.part_id}</div>}
            <div>
                流程 {formatFixed(detail.flow_ms)} ms　
                <LatencyLabel /> {formatFixed(detail.latency_ms)} ms
            </div>
            {detail.error && (
                <p className="error">
                    {detail.error.code} · {detail.error.message}
                </p>
            )}
            <CameraTabs
                inputs={detail.images?.map((i) => i.input) ?? []}
                current={input}
                select={(name) => {
                    if (name === input) return;
                    setImage(undefined);
                    setZoom(false);
                    setError("");
                    setSelected(name);
                }}
            />
            {image ? (
                <TryImageView image={image} shapes={shapes} onZoom={() => setZoom(true)} />
            ) : (
                <p className="placeholder">
                    {error || (detail.image ? "正在取图…" : "这件没存图")}
                </p>
            )}
            {image && onTry && (
                <button className="primary" onClick={() => onTry(detail)}>
                    {input ? "在流程页试跑这一件" : "在流程页试跑这张"}
                </button>
            )}
            {image && zoom && (
                <TryZoom
                    title={"记录 #" + id}
                    image={image}
                    shapes={shapes}
                    load={loadImage}
                    onOffline={onOffline}
                    onClose={() => setZoom(false)}
                />
            )}
            <section className="try-outputs">
                <h4>流程输出</h4>
                {Object.entries(detail.outputs).map(([key, out]) => (
                    <div key={key}>
                        <code>{key}</code> {outputBrief({ [key]: out }, 20)}
                        <RawOutput out={out} />
                    </div>
                ))}
            </section>
        </article>
    );
}
