// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面：每个工位一格，按工位数自动排，整屏放下不滚动。上面显示对接状态和开始运行失败的原因。

import { useCallback, useEffect, useState, useSyncExternalStore } from "react";
import { useAcceleration } from "../accelerationState";
import type { LockInfo, RunState } from "../api/types";
import type { FlowConfigEvent } from "../flow/liveParams";
import { gridSize, outputLimit } from "../layout";
import { cameraKey, type PreviewStore } from "../live/previewStore";
import { type LiveStore, NO_LIVE } from "../live/stationLive";
import { ConfirmDialog } from "./ConfirmDialog";
import { IntegrationBar } from "./IntegrationBar";
import { LiveParamsDrawer } from "./LiveParamsDrawer";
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
    // 调参数栏里有没应用的改动：换页面、退出登录前要先问。
    onUnsavedChange(unsaved: boolean): void;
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
    onUnsavedChange,
}: Props) {
    const snapshot = useSyncExternalStore(live.subscribe, live.getSnapshot);
    const { acceleration } = useAcceleration();
    const [paramsStation, setParamsStation] = useState<string | null>(null);
    const [paramsUnsaved, setParamsUnsaved] = useState(false);
    const [paramsBusy, setParamsBusy] = useState(false);
    // 等确认丢掉改动：确认以后打开哪个工位的栏，station 为 null 是关掉。
    const [leaveParams, setLeaveParams] = useState<{ station: string | null } | null>(null);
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

    const reportUnsaved = useCallback(
        (unsaved: boolean) => {
            setParamsUnsaved(unsaved);
            onUnsavedChange(unsaved);
            if (!unsaved) setLeaveParams(null); // 栏已经收起来了（例如登录失效），不用再问
        },
        [onUnsavedChange],
    );

    // 换工位、关掉。正在应用时等它做完：现在解锁的话，可能没改成也没人看见。
    const switchParams = useCallback(
        (station: string | null) => {
            if (paramsBusy) return;
            if (paramsUnsaved) setLeaveParams({ station });
            else setParamsStation(station);
        },
        [paramsBusy, paramsUnsaved],
    );
    const toggleParams = useCallback(
        (id: string) => switchParams(paramsStation === id ? null : id),
        [switchParams, paramsStation],
    );
    const closeParams = useCallback(() => switchParams(null), [switchParams]);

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
                        onUnsavedChange={reportUnsaved}
                        onBusyChange={setParamsBusy}
                        onClose={closeParams}
                    />
                )}
            </div>
            {leaveParams !== null && activeStation !== null && (
                <ConfirmDialog
                    title={leaveParams.station === null ? "关掉调参数栏" : "换工位"}
                    message={`工位 ${activeStation.id} 有参数改动还没应用，${
                        leaveParams.station === null ? "关掉" : "换工位"
                    }会丢掉这些改动。`}
                    confirmText="丢掉改动"
                    onConfirm={() => {
                        setLeaveParams(null);
                        setParamsStation(leaveParams.station);
                    }}
                    onCancel={() => setLeaveParams(null)}
                />
            )}
        </section>
    );
}
