// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面：每个工位一格，按工位数自动排，整屏放下不滚动。上面显示对接状态和开始运行失败的原因。

import { useEffect, useSyncExternalStore } from "react";
import type { RunState } from "../api/types";
import { gridSize, outputLimit } from "../layout";
import type { PreviewStore } from "../live/previewStore";
import { type LiveStore, NO_LIVE } from "../live/stationLive";
import { IntegrationBar } from "./IntegrationBar";
import { StationTile } from "./StationTile";

interface Props {
    run: RunState | null;
    live: LiveStore;
    previews: PreviewStore;
    integrationKey: number; // 重新连上服务、有人改了对接设置就加一
}

export function RunView({ run, live, previews, integrationKey }: Props) {
    const snapshot = useSyncExternalStore(live.subscribe, live.getSnapshot);
    // 工位列表（换行隔开）；还没读到运行状态时为 null。
    const stationKey = run === null ? null : run.stations.map((s) => s.id).join("\n");

    // 换过工位文件以后，不在的工位的图释放掉。
    useEffect(() => {
        if (stationKey !== null) previews.retain(stationKey.split("\n"));
    }, [stationKey, previews]);

    if (run === null) return <p className="placeholder">正在读运行状态…</p>;
    if (run.stations.length === 0) {
        return <p className="placeholder">工位文件里没有工位。</p>;
    }
    const grid = gridSize(run.stations.length);
    const maxOutputs = outputLimit(grid);
    const running = run.state === "running";
    return (
        <section className="run-view">
            <IntegrationBar reloadKey={integrationKey} />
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
                        previews={previews}
                        maxOutputs={maxOutputs}
                    />
                ))}
            </ul>
        </section>
    );
}
