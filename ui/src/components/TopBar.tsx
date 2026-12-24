// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 顶栏：工位文件名、页面切换（运行、记录、流程、模型、对接、账号、服务信息）、运行状态、和服务的连接、开始和停止（只给工程师和管理员）、
// 当前用户和角色、登录退出。

import { useEffect, useState } from "react";
import type { Me, RunState, ServiceInfo } from "../api/types";
import type { ConnectionStatus } from "../live/liveClient";
import { RUN_STATE_TEXT, userText } from "../text";

export type View = "run" | "records" | "flow" | "models" | "integration" | "accounts" | "info";
export type RunAction = "start" | "stop";

interface Props {
    info: ServiceInfo | null;
    me: Me | null;
    run: RunState | null;
    connection: ConnectionStatus | null; // null：还没开始连
    view: View | null; // null：不显示页面切换（还没登录时）
    pending: RunAction | null; // 点了开始或停止、请求还没返回
    authExpired?: boolean; // 有没保存的改动，留着等重新登录
    onView(view: View): void;
    onRun(action: RunAction): void;
    onLogin(): void;
    onLogout(): void;
}

function connectionText(c: ConnectionStatus | null): string {
    if (c === null) return "未连接";
    switch (c.state) {
        case "connecting":
            return "正在连接…";
        case "open":
            return "已连接";
        case "retrying":
            return "已断开，正在重连";
        case "rejected":
            return "要重新登录";
    }
}

// active 期间每秒加一，从 0 开始；不 active 时为 0。
function useElapsedSeconds(active: boolean): number {
    const [elapsed, setElapsed] = useState(0);
    useEffect(() => {
        if (!active) return;
        const started = Date.now();
        const timer = setInterval(() => {
            setElapsed(Math.floor((Date.now() - started) / 1000));
        }, 1000);
        return () => {
            clearInterval(timer);
            setElapsed(0);
        };
    }, [active]);
    return active ? elapsed : 0;
}

// 开始、停止两个按钮分开放，不做成一个来回切换的按钮：连点两下不会刚开始就停掉。
// 带模型的流程开始要几秒到几十秒，按钮上显示已经等了几秒。
function RunControls({
    run,
    pending,
    onRun,
}: {
    run: RunState;
    pending: RunAction | null;
    onRun(action: RunAction): void;
}) {
    const starting = run.state === "starting" || pending === "start";
    const stopping = run.state === "stopping" || pending === "stop";
    const elapsed = useElapsedSeconds(starting || stopping);
    const waited = elapsed >= 2 ? `（${elapsed} 秒）` : "";
    return (
        <div className="run-controls">
            <button
                type="button"
                className="start"
                disabled={run.state !== "stopped" || pending !== null}
                onClick={() => onRun("start")}
            >
                {starting ? `正在开始…${waited}` : "开始运行"}
            </button>
            <button
                type="button"
                className="stop"
                disabled={run.state !== "running" || pending !== null}
                onClick={() => onRun("stop")}
            >
                {stopping ? `正在停止…${waited}` : "停止运行"}
            </button>
        </div>
    );
}

export function TopBar(props: Props) {
    const {
        info,
        me,
        run,
        connection,
        view,
        pending,
        authExpired = false,
        onView,
        onRun,
        onLogin,
        onLogout,
    } = props;
    const canControl = !authExpired && me !== null && me.role !== "viewer" && run !== null;
    return (
        <header className="top-bar">
            <div className="title">
                <span className="product">OpenInspect</span>
                <span className="station-file" data-testid="station-file">
                    {info?.station_file_name ?? ""}
                </span>
            </div>
            {view !== null && (
                <nav className="views">
                    <button
                        type="button"
                        aria-pressed={view === "run"}
                        onClick={() => onView("run")}
                    >
                        运行
                    </button>
                    <button
                        type="button"
                        aria-pressed={view === "records"}
                        onClick={() => onView("records")}
                    >
                        记录
                    </button>
                    <button
                        type="button"
                        aria-pressed={view === "flow"}
                        onClick={() => onView("flow")}
                    >
                        流程
                    </button>
                    <button
                        type="button"
                        aria-pressed={view === "models"}
                        onClick={() => onView("models")}
                    >
                        模型
                    </button>
                    <button
                        type="button"
                        aria-pressed={view === "integration"}
                        onClick={() => onView("integration")}
                    >
                        对接
                    </button>
                    <button
                        type="button"
                        aria-pressed={view === "accounts"}
                        onClick={() => onView("accounts")}
                    >
                        账号
                    </button>
                    <button
                        type="button"
                        aria-pressed={view === "info"}
                        onClick={() => onView("info")}
                    >
                        服务信息
                    </button>
                </nav>
            )}
            <div className="status">
                <span className={`badge run-${run?.state ?? "unknown"}`} data-testid="run-state">
                    {run === null ? "—" : RUN_STATE_TEXT[run.state]}
                </span>
                <span
                    className={`badge connection-${connection?.state ?? "idle"}`}
                    data-testid="connection"
                >
                    {connectionText(connection)}
                </span>
            </div>
            {canControl && <RunControls run={run} pending={pending} onRun={onRun} />}
            <div className="account">
                {me !== null && (
                    <span data-testid="user">
                        {authExpired ? `${me.user ?? "本机"} · 登录已失效` : userText(me)}
                    </span>
                )}
                {me?.user != null && !authExpired ? (
                    <button type="button" onClick={onLogout}>
                        退出登录
                    </button>
                ) : (
                    me !== null && (
                        <button type="button" onClick={onLogin}>
                            登录
                        </button>
                    )
                )}
            </div>
        </header>
    );
}
