// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// WebSocket 消息（docs/api/service-api.md 第 4 节），以及页面和 Worker 之间的消息。

import type {
    Acceleration,
    FlowParamsApplied,
    GpuCheck,
    LockInfo,
    Replay,
    Role,
    RunError,
    RunState,
    RunStateName,
    StationStateName,
    PartImage,
    StationStats,
    TrainingJob,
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
    locks: LockInfo[];
}

export interface RunStateMessage {
    type: "run_state";
    time: string;
    state: RunStateName;
    by: string | null;
    error: RunError | null;
}

export interface CameraMessage {
    input?: string; // 几台相机的工位才有：是哪台相机
    type: "camera";
    time: string;
    station: string;
    event: "waiting" | "connected" | "disconnected" | "reconnect_error";
    is_reconnect: boolean;
    message: string;
    station_state: StationStateName;
}

export interface OutputValue {
    input?: string | null; // 画在哪台相机的图上，null 的不画；一台相机的工位没有
    type: string;
    value: unknown;
}

export interface CycleMessage {
    images?: PartImage[]; // 几台相机的工位才有
    type: "cycle";
    time: string;
    station: string;
    seq: number;
    frame_id: number;
    part_id: string | null; // 工件编号，外面没给、图上也没读到时为 null
    trigger_id: number | null; // 是哪个拍照信号拍的；不是等信号拍照的工位为 null
    outcome: "pass" | "fail" | "none" | "error";
    error: RunError | null;
    flow_ms: number;
    latency_ms: number;
    outputs: Record<string, OutputValue>;
}

// 一个拍照信号没拍成，不管信号从哪来。trigger_id：当场被拒绝的为 null。
export interface TriggerMissedMessage {
    missing?: string[]; // 几台相机的工位才有：缺哪几台相机的图
    type: "trigger_missed";
    time: string;
    station: string;
    trigger_id: number | null;
    reason: "not_running" | "not_ready" | "busy" | "no_image";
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
    what: "station_file" | "flow" | "integration" | "https";
    stations: string[];
    revision: string | null; // https 时为 null
    applied?: FlowParamsApplied[];
    by: string | null;
}

// 模型库里多了、少了一个模型。
export interface ModelsChangedMessage {
    type: "models_changed";
    time: string;
    model: string;
    change: "added" | "deleted";
    by: string | null;
}

// 字模库里存了、删了一个字模文件。
export interface FontsChangedMessage {
    type: "fonts_changed";
    time: string;
    font: string;
    change: "saved" | "deleted";
    by: string | null;
}

// Python 算子的脚本存了、删了。
export interface PythonChangedMessage {
    type: "python_changed";
    time: string;
    operator: string | null;
    change: "saved" | "deleted" | "packages";
    by: string | null;
}

// 训练任务的状态变了、有新进度。
export interface TrainingJobMessage {
    type: "training_job";
    time: string;
    job: TrainingJob;
}

// 显卡加速的状态变了。
export interface AccelerationMessage {
    type: "acceleration";
    time: string;
    acceleration: Acceleration;
    by: string | null;
}

// 显卡检查的进度。
export interface AccelerationCheckMessage {
    type: "acceleration_check";
    time: string;
    check: GpuCheck;
}

export interface DroppedMessage {
    type: "dropped";
    time: string;
    previews: number;
    cycles: number;
}

// 锁的变化：锁定、解锁、过期、被管理员解开。lock 为 null 表示解开了；续期不推。
export interface LockMessage {
    type: "lock";
    time: string;
    target: LockInfo["target"];
    path: string;
    stations: string[];
    lock: LockInfo | null;
}

// 服务看不懂客户端发的消息时回的，连接不断。
export interface ServerErrorMessage {
    type: "error";
    code: string;
    message: string;
}

export type ServerMessage =
    | { type: "replay"; time: string; replay: Replay }
    | WelcomeMessage
    | RunStateMessage
    | CameraMessage
    | CycleMessage
    | TriggerMissedMessage
    | StatsMessage
    | ConfigChangedMessage
    | ModelsChangedMessage
    | FontsChangedMessage
    | PythonChangedMessage
    | TrainingJobMessage
    | AccelerationMessage
    | AccelerationCheckMessage
    | LockMessage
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
