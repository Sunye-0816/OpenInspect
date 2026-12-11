// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 顶栏：工位文件名、运行状态、当前用户和角色、登录退出，以及页面切换。

import type { Me, RunState, ServiceInfo } from "../api/types";
import { RUN_STATE_TEXT, userText } from "../text";

export type View = "run" | "info";

interface Props {
    info: ServiceInfo | null;
    me: Me | null;
    run: RunState | null;
    view: View | null; // null：不显示页面切换（还没登录时）
    onView(view: View): void;
    onLogin(): void;
    onLogout(): void;
}

export function TopBar({ info, me, run, view, onView, onLogin, onLogout }: Props) {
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
            </div>
            <div className="account">
                {me !== null && <span data-testid="user">{userText(me)}</span>}
                {me?.user != null ? (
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
