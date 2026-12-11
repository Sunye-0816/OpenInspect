// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// WebSocket 消息（docs/api/service-api.md 第 4 节），以及页面和 Worker 之间的消息。

import type {
    Role,
    RunError,
    RunState,
    RunStateName,
    StationStateName,
    StationStats,
} from "../api/types";
import type { ImageHeader } from "./oiim";

// 4.2 subscribe（hello 里的 subscribe 同样）。没写的字段服务用默认值。
export interface Subscription {
    stations?: string[];
    results?: boolean;
    stats?: boolean;
    preview?: { max_side: number; max_fps: number };
}

export interface WelcomeMessage {
    type: "welcome";
    api_version: number;
    user: string | null;
    role: Role;
    server_time: string;
    run: RunState;
    locks: unknown[];
}

export interface RunStateMessage {
    type: "run_state";
    time: string;
    state: RunStateName;
    by: string | null;
    error: RunError | null;
}

export interface CameraMessage {
    type: "camera";
    time: string;
    station: string;
    event: "waiting" | "connected" | "disconnected" | "reconnect_error";
    is_reconnect: boolean;
    message: string;
    station_state: StationStateName;
}

export interface OutputValue {
    type: string;
    value: unknown;
}

export interface CycleMessage {
    type: "cycle";
    time: string;
    station: string;
    seq: number;
    frame_id: number;
    outcome: "pass" | "fail" | "none" | "error";
    error: RunError | null;
    flow_ms: number;
    latency_ms: number;
    outputs: Record<string, OutputValue>;
}

export interface StatsMessage {
    type: "stats";
    time: string;
    stations: {
        id: string;
        state: StationStateName;
        interval: StationStats;
        total: StationStats;
    }[];
}

export interface ConfigChangedMessage {
    type: "config_changed";
    time: string;
    what: "station_file" | "flow";
    stations: string[];
    revision: string;
    by: string | null;
}

export interface DroppedMessage {
    type: "dropped";
    time: string;
    previews: number;
    cycles: number;
}

// 服务看不懂客户端发的消息时回的，连接不断。
export interface ServerErrorMessage {
    type: "error";
    code: string;
    message: string;
}

// lock 消息到工程师画面（任务 024）再用。
export type ServerMessage =
    | WelcomeMessage
    | RunStateMessage
    | CameraMessage
    | CycleMessage
    | StatsMessage
    | ConfigChangedMessage
    | DroppedMessage
    | ServerErrorMessage;

// 页面发给 Worker 的。
export type ToWorker =
    | { kind: "connect"; url: string; token: string | null; subscribe: Subscription }
    | { kind: "subscribe"; subscribe: Subscription }
    | { kind: "disconnect" };

// Worker 发给页面的。closed 的 retryInMs 为 null 时不再重连（关闭码 4401：令牌不对，要重新登录）。
export type FromWorker =
    | { kind: "connecting" }
    | { kind: "open" }
    | { kind: "closed"; code: number; retryInMs: number | null }
    | { kind: "message"; message: ServerMessage }
    | { kind: "preview"; header: ImageHeader; bitmap: ImageBitmap }
    | { kind: "bad_data"; detail: string };
