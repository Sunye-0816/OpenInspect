// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 按推送的消息更新运行状态：welcome 给全量，run_state、camera、stats 改其中一部分。

import type { RunState, StationStateName } from "../api/types";
import type { ServerMessage } from "./messages";

export function applyMessage(run: RunState | null, m: ServerMessage): RunState | null {
    if (m.type === "welcome") return m.run;
    if (run === null) return run;
    switch (m.type) {
        case "run_state":
            return {
                ...run,
                state: m.state,
                started_by: m.state === "starting" ? m.by : run.started_by,
                // 开始失败时带原因；开始成功以后清掉（同 GET /api/v1/run 的 last_error）。
                last_error:
                    m.error !== null
                        ? { ...m.error, time: m.time }
                        : m.state === "running"
                          ? null
                          : run.last_error,
            };
        case "camera":
            return {
                ...run,
                stations: run.stations.map((s) => {
                    if (s.id !== m.station) return s;
                    if (!m.input || !s.cameras)
                        return { ...s, state: m.station_state, camera_message: m.message };
                    const state: StationStateName =
                        m.event === "connected"
                            ? "running"
                            : m.event === "waiting"
                              ? "waiting_camera"
                              : "reconnecting";
                    const cameras = s.cameras.map((c) =>
                        c.input === m.input ? { ...c, state, message: m.message } : c,
                    );
                    const first = cameras.find(
                        (c) => c.state === "waiting_camera" || c.state === "reconnecting",
                    );
                    return {
                        ...s,
                        cameras,
                        state: m.station_state,
                        camera_message: first ? first.input + ": " + first.message : "",
                    };
                }),
            };
        case "stats":
            return {
                ...run,
                stations: run.stations.map((s) => {
                    const update = m.stations.find((u) => u.id === s.id);
                    return update === undefined
                        ? s
                        : { ...s, state: update.state, total: update.total };
                }),
            };
        case "config_changed":
            if (m.what !== "flow" || m.revision === null || !m.applied?.length) return run;
            return {
                ...run,
                stations: run.stations.map((s) =>
                    m.applied!.some((a) => a.station === s.id)
                        ? { ...s, flow_revision: m.revision }
                        : s,
                ),
            };
        default:
            return run;
    }
}
