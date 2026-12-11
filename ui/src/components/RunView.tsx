// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面。这一版只列出打开页面时读到的工位和状态；实时更新、预览图、判定和计数在任务 023
// 后面的 PR 加上。

import type { RunState } from "../api/types";
import { STATION_STATE_TEXT } from "../text";

export function RunView({ run }: { run: RunState | null }) {
    if (run === null) return <p className="placeholder">正在读运行状态…</p>;
    return (
        <section className="run-view">
            {run.last_error !== null && (
                <p className="error" role="alert">
                    开始运行失败：{run.last_error.message}
                </p>
            )}
            <ul className="stations">
                {run.stations.map((s) => (
                    <li key={s.id} data-testid={`station-${s.id}`}>
                        <span className="station-id">{s.id}</span>
                        <span className="station-state">{STATION_STATE_TEXT[s.state]}</span>
                        <span>已检 {s.total.cycles} 件</span>
                    </li>
                ))}
            </ul>
        </section>
    );
}
