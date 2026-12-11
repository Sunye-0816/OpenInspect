// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面：每个工位一格，按工位数自动排，整屏放下不滚动。开始运行失败时在上面显示原因。

import { useSyncExternalStore } from "react";
import type { RunState } from "../api/types";
import { gridSize, outputLimit } from "../layout";
import { type LiveStore, NO_LIVE } from "../live/stationLive";
import { StationTile } from "./StationTile";

interface Props {
    run: RunState | null;
    live: LiveStore;
}

export function RunView({ run, live }: Props) {
    const snapshot = useSyncExternalStore(live.subscribe, live.getSnapshot);

    if (run === null) return <p className="placeholder">正在读运行状态…</p>;
    if (run.stations.length === 0) {
        return <p className="placeholder">工位文件里没有工位。</p>;
    }
    const grid = gridSize(run.stations.length);
    const maxOutputs = outputLimit(grid);
    const running = run.state === "running";
    return (
        <section className="run-view">
            {run.state === "stopped" && run.last_error !== null && (
                <p className="run-error" role="alert" data-testid="run-error">
                    开始运行失败：{run.last_error.message}
                </p>
            )}
            <ul
                className="tiles"
                style={{
                    gridTemplateColumns: `repeat(${grid.cols}, minmax(0, 1fr))`,
                    gridTemplateRows: `repeat(${grid.rows}, minmax(0, 1fr))`,
                }}
            >
                {run.stations.map((s) => (
                    <StationTile
                        key={s.id}
                        station={s}
                        live={snapshot.get(s.id) ?? NO_LIVE}
                        running={running}
                        maxOutputs={maxOutputs}
                    />
                ))}
            </ul>
        </section>
    );
}
