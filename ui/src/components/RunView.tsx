// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面：每个工位一格，按工位数自动排，整屏放下不滚动。上面显示对接状态和开始运行失败的原因。

import { useCallback, useEffect, useState, useSyncExternalStore } from "react";
import { useAcceleration } from "../accelerationState";
import type { LockInfo, RunState } from "../api/types";
import { gridSize, outputLimit } from "../layout";
import { cameraKey, type PreviewStore } from "../live/previewStore";
import { type LiveStore, NO_LIVE } from "../live/stationLive";
import { IntegrationBar } from "./IntegrationBar";
import { type FlowConfigEvent, LiveParamsDrawer } from "./LiveParamsDrawer";
import { StationTile } from "./StationTile";

interface Props {
    run: RunState | null;
    live: LiveStore;
    previews: PreviewStore;
    integrationKey: number; // 重新连上服务、有人改了对接设置就加一
    canShoot: boolean; // 能给拍照信号、调参数：工程师、管理员
    locks: readonly LockInfo[];
    flowConfigEvent: FlowConfigEvent | null;
    authPaused: boolean;
}

export function RunView({
    run,
    live,
    previews,
    integrationKey,
    canShoot,
    locks,
    flowConfigEvent,
    authPaused,
}: Props) {
    const snapshot = useSyncExternalStore(live.subscribe, live.getSnapshot);
    const { acceleration } = useAcceleration();
    const [paramsStation, setParamsStation] = useState<string | null>(null);
    // 工位列表（换行隔开）；还没读到运行状态时为 null。
    const stationKey =
        run === null
            ? null
            : run.stations
                  .flatMap((s) => [s.id, ...(s.cameras ?? []).map((c) => cameraKey(s.id, c.input))])
                  .join("\n");

    // 换过工位文件以后，不在的工位的图释放掉。
    useEffect(() => {
        if (stationKey !== null) previews.retain(stationKey.split("\n"));
    }, [stationKey, previews]);

    // 失去权限或工位被删时收起调参数栏。
    useEffect(() => {
        if (!canShoot) {
            setParamsStation(null);
            return;
        }
        if (
            paramsStation !== null &&
            run !== null &&
            !run.stations.some((s) => s.id === paramsStation)
        ) {
            setParamsStation(null);
        }
    }, [canShoot, paramsStation, run]);

    const toggleParams = useCallback((id: string) => {
        setParamsStation((cur) => (cur === id ? null : id));
    }, []);
    const closeParams = useCallback(() => setParamsStation(null), []);

    if (run === null) return <p className="placeholder">正在读运行状态…</p>;
    if (run.stations.length === 0) {
        return <p className="placeholder">工位文件里没有工位。</p>;
    }
    const grid = gridSize(run.stations.length);
    const maxOutputs = outputLimit(grid);
    const running = run.state === "running";
    const activeStation =
        paramsStation === null ? null : (run.stations.find((s) => s.id === paramsStation) ?? null);
    return (
        <section className="run-view">
            <IntegrationBar reloadKey={integrationKey} />
            {run.state === "stopped" && run.last_error !== null && (
                <p className="run-error" role="alert" data-testid="run-error">
                    开始运行失败：{run.last_error.message}
                </p>
            )}
            {run.state === "starting" && acceleration?.state === "on" && (
                <p className="run-note" role="status" data-testid="gpu-preparing">
                    正在开始。换过模型、显卡或者驱动以后的第一次，要为这块显卡准备模型，可能要几分钟。
                </p>
            )}
            <div className="run-main">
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
                            canShoot={canShoot}
                            paramsActive={activeStation?.id === s.id}
                            onOpenParams={canShoot ? toggleParams : undefined}
                            previews={previews}
                            maxOutputs={maxOutputs}
                            acceleration={acceleration}
                        />
                    ))}
                </ul>
                {activeStation !== null && (
                    <LiveParamsDrawer
                        key={activeStation.id}
                        station={activeStation}
                        running={running}
                        locks={locks}
                        flowConfigEvent={flowConfigEvent}
                        authPaused={authPaused}
                        onClose={closeParams}
                    />
                )}
            </div>
        </section>
    );
}
