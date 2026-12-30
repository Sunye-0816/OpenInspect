// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面上一个工位的格子：工位名、工件编号、相机状态、这一件的判定，预览图，图旁边的输出和计数，
// 最下面是流程出错和相机事件的原因。放不下的名字和原因用省略号截断，鼠标停上去看全文。
// 等信号拍照的工位，工程师多一个“拍一张”按钮，最下面写最近一次没拍成的原因，不管信号从哪来。

import { memo, useEffect, useState } from "react";
import { deviceLabel } from "../acceleration";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { Acceleration, StationRun, StationStats } from "../api/types";
import { cameraKey, type PreviewStore } from "../live/previewStore";
import type { StationLive } from "../live/stationLive";
import { limitText, oneLineText, type OutputItem, summarizeOutputs } from "../outputs";
import {
    formatFixed,
    formatNumber,
    MISSED_TEXT,
    OUTCOME_TEXT,
    STATION_STATE_TEXT,
    timeText,
} from "../text";
import { LatencyLabel } from "./LatencyLabel";
import { PreviewCanvas } from "./PreviewCanvas";

interface Props {
    station: StationRun;
    live: StationLive;
    running: boolean; // 整个运行在“运行中”：每秒的统计才有意义
    canShoot: boolean; // 能给拍照信号、运行中调参数：工程师、管理员
    paramsActive?: boolean;
    onOpenParams?(station: string): void;
    previews: PreviewStore;
    maxOutputs: number;
    acceleration: Acceleration | null; // 没读到时为 null
}

function OutputRow({ item }: { item: OutputItem }) {
    switch (item.kind) {
        case "measurement": {
            const unit = item.unit === "" ? "" : ` ${item.unit}`;
            // 几台相机常用同样的算子，测量名一样，前面写上是哪台相机的。
            const name = item.camera === undefined ? item.name : `${item.camera} · ${item.name}`;
            return (
                <li className={`output verdict-${item.verdict}`} data-verdict={item.verdict}>
                    <span className="name" title={name}>
                        {name}
                    </span>
                    <span className="value">
                        {formatNumber(item.value)}
                        {unit}
                    </span>
                    <span className="limits">{limitText(item.lower, item.upper)}</span>
                </li>
            );
        }
        case "anomaly":
            return (
                <li className="output">
                    <span className="name" title={`${item.key} 异常分数`}>
                        {item.key} 异常分数
                    </span>
                    <span className="value">{formatFixed(item.score, 3)}</span>
                </li>
            );
        case "text":
            // 可能很长：名字下面单独一行，放不下的截掉，悬停看全文。
            return (
                <li className="output">
                    <span className="name" title={item.key}>
                        {item.key}
                    </span>
                    <span className="text" title={item.text}>
                        {oneLineText(item.text)}
                    </span>
                </li>
            );
        case "value":
            return (
                <li className="output">
                    <span className="name" title={item.key}>
                        {item.key}
                    </span>
                    <span className="value">{item.text}</span>
                </li>
            );
    }
}

function Counter({ label, value, testId }: { label: string; value: string; testId: string }) {
    return (
        <div className="counter">
            <dt>{label}</dt>
            <dd data-testid={testId}>{value}</dd>
        </div>
    );
}

const isMissReason = (reason: string): reason is keyof typeof MISSED_TEXT => reason in MISSED_TEXT;

// 给一次拍照信号。
function ShootButton(props: {
    station: string;
    disabled: boolean;
    onError(text: string | null): void;
}) {
    const [busy, setBusy] = useState(false);
    async function shoot() {
        setBusy(true);
        props.onError(null);
        try {
            await api.trigger(props.station);
        } catch (e) {
            if (!(e instanceof ApiError)) props.onError(`没拍：${String(e)}`);
            else if (isMissReason(e.reason)) props.onError(MISSED_TEXT[e.reason]);
            else props.onError(`没拍：${describeError(e)}`);
        } finally {
            setBusy(false);
        }
    }
    return (
        <button
            type="button"
            className="shoot"
            data-testid="shoot"
            disabled={props.disabled || busy}
            onClick={() => void shoot()}
        >
            拍一张
        </button>
    );
}

// 耗时的 p95：运行中看上一秒的，停下以后看整次运行的；没有成功的件时写“—”。
function p95(stats: StationStats | null, key: "flow_ms" | "latency_ms"): string {
    if (stats === null || stats.timing_count === 0) return "—";
    return `${formatFixed(stats[key].p95)} ms`;
}

export const StationTile = memo(function StationTile({
    station,
    live,
    running,
    canShoot,
    paramsActive = false,
    onOpenParams,
    previews,
    maxOutputs,
    acceleration,
}: Props) {
    const { cycle, missed } = live;
    const { cameras, pairing } = station;
    const onCommand = station.trigger === "command";
    // 点“拍一张”没拍成的原因，之后又有新的消息就清掉。
    const [shootError, setShootError] = useState<string | null>(null);
    useEffect(() => setShootError(null), [cycle?.seq, missed, running]);
    const interval = running ? live.interval : null;
    const total = station.total;
    const timing = running ? interval : total;
    const outcome = cycle?.outcome ?? null;
    const summary = cycle === null ? null : summarizeOutputs(cycle.outputs, maxOutputs);
    const device = deviceLabel(station, acceleration);
    const cycleError = cycle?.outcome === "error" ? cycle.error : null;

    return (
        <li className="tile" data-testid={`station-${station.id}`}>
            <header className="tile-head">
                <span className="station-id" title={station.id}>
                    {station.id}
                </span>
                {cycle !== null && cycle.part_id !== null && (
                    <span className="part-id" data-testid="part-id" title={cycle.part_id}>
                        {cycle.part_id}
                    </span>
                )}
                {device !== null && (
                    <span
                        className={`device-label ${device.warn ? "warn" : ""}`}
                        data-testid="device"
                        title={device.detail}
                    >
                        {device.text}
                    </span>
                )}
                {onCommand && canShoot && (
                    <ShootButton
                        station={station.id}
                        disabled={!running || station.state !== "running"}
                        onError={setShootError}
                    />
                )}
                {canShoot && onOpenParams !== undefined && (
                    <button
                        type="button"
                        className="tile-params-btn"
                        data-testid="live-params-open"
                        aria-pressed={paramsActive}
                        onClick={() => onOpenParams(station.id)}
                    >
                        调参数
                    </button>
                )}
                <span className={`badge camera-${station.state}`} data-testid="camera-state">
                    {STATION_STATE_TEXT[station.state]}
                </span>
                <span
                    className={`verdict outcome-${outcome ?? "empty"}`}
                    data-testid="verdict"
                    title={cycle === null ? "还没有结果" : `第 ${cycle.seq} 件`}
                >
                    {outcome === null ? "—" : OUTCOME_TEXT[outcome]}
                </span>
            </header>
            <div className="tile-body">
                {cameras ? (
                    <div
                        className="camera-grid"
                        style={{
                            gridTemplateColumns:
                                "repeat(" +
                                Math.max(2, Math.ceil(cameras.length / 2)) +
                                ",minmax(0,1fr))",
                        }}
                    >
                        {cameras.map((c) => (
                            <div className="camera-cell" key={c.input}>
                                <PreviewCanvas
                                    station={cameraKey(station.id, c.input)}
                                    store={previews}
                                />
                                <span title={c.input}>{c.input}</span>
                                {(c.state === "reconnecting" || c.state === "waiting_camera") && (
                                    <strong title={c.message}>
                                        {c.message || STATION_STATE_TEXT[c.state]}
                                    </strong>
                                )}
                            </div>
                        ))}
                    </div>
                ) : (
                    <PreviewCanvas station={station.id} store={previews} />
                )}
                <div className="tile-side">
                    {summary !== null && summary.items.length > 0 && (
                        <ul className="outputs" data-testid="outputs">
                            {summary.items.map((item, i) => (
                                <OutputRow key={i} item={item} />
                            ))}
                            {summary.more > 0 && <li className="more">还有 {summary.more} 项</li>}
                        </ul>
                    )}
                    <dl className="counters">
                        <Counter label="总数" value={String(total.cycles)} testId="total" />
                        <Counter label="OK" value={String(total.pass_count)} testId="pass" />
                        <Counter label="NG" value={String(total.fail_count)} testId="fail" />
                        <Counter label="出错" value={String(total.error_count)} testId="errors" />
                        <Counter
                            label="每秒"
                            value={
                                interval === null ? "—" : `${formatFixed(interval.rate_per_sec)} 件`
                            }
                            testId="rate"
                        />
                        {onCommand || cameras ? (
                            <Counter
                                label="没拍成"
                                value={String(total.missed_triggers)}
                                testId="missed-total"
                            />
                        ) : (
                            <Counter
                                label="丢帧"
                                value={String(total.dropped_frames)}
                                testId="dropped"
                            />
                        )}
                        <Counter
                            label="流程 p95"
                            value={p95(timing, "flow_ms")}
                            testId="flow-p95"
                        />
                        <div className="counter latency-counter">
                            <dt>
                                <LatencyLabel p95 />
                            </dt>
                            <dd data-testid="latency-p95">{p95(timing, "latency_ms")}</dd>
                        </div>
                    </dl>
                </div>
            </div>
            {cycleError !== null && (
                <p
                    className="tile-note cycle-error"
                    data-testid="cycle-error"
                    title={cycleError.message}
                >
                    流程出错：{cycleError.message}
                </p>
            )}
            {/* 相机没连上时下面写着原因，这里不再多占一行 */}
            {(onCommand || cameras) &&
                station.camera_message === "" &&
                (shootError ?? missed) !== null && (
                    <p className="tile-note trigger-missed" data-testid="trigger-missed">
                        {shootError ??
                            (missed !== null &&
                                `${timeText(missed.time).slice(11)} ${missed.missing?.length ? "少了 " + missed.missing.join("、") + " 的图" : MISSED_TEXT[missed.reason]}`)}
                    </p>
                )}
            {pairing &&
                pairing.min_interval_ms !== null &&
                pairing.min_interval_ms < 2 * pairing.window_ms && (
                    <p
                        className="tile-note trigger-missed"
                        data-testid="pair-warning"
                        title="窗口要小于两件最短间隔的一半，不然少一张图时会把前后两件凑到一起。在流程页的“拍照方式”里改。"
                    >
                        配对窗口 {pairing.window_ms} 毫秒太大，两件最短只隔{" "}
                        {formatFixed(pairing.min_interval_ms)} 毫秒，请调小。
                    </p>
                )}
            {station.camera_message !== "" && (
                <p
                    className="tile-note camera-message"
                    data-testid="camera-message"
                    title={station.camera_message}
                >
                    相机：{station.camera_message}
                </p>
            )}
        </li>
    );
});
