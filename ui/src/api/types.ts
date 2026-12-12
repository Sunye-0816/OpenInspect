// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务接口（docs/api/service-api.md）里界面用到的 JSON。字段名照接口文档原样。

export type Role = "viewer" | "engineer" | "admin";

// 3.1 服务信息
export interface ServiceInfo {
    service: string;
    service_version: string;
    api_version: number;
    plugin_abi_version: number;
    started_at: string;
    station_file_name: string;
    login_required: boolean;
}

// 第 2 节：登录和当前身份
export interface LoginResult {
    token: string;
    user: string;
    role: Role;
    expires_at: string;
}

export interface Me {
    user: string | null;
    role: Role;
    expires_at: string | null;
    client: string;
}

// 3.2 注册表。label 是界面上显示的中文名，插件没写时为空字符串（界面显示 name）；summary、description 是英文。
export interface PortInfo {
    name: string;
    type: string;
    label: string;
}

export interface ParamChoice {
    value: string;
    label: string;
}

export interface ParamInfo {
    name: string;
    label: string;
    description: string;
    type: string;
    default: unknown;
    min?: number;
    max?: number;
    unit: string;
    choices: ParamChoice[];
    advanced: boolean;
}

export interface OperatorInfo {
    name: string;
    label: string;
    version: string;
    license: string;
    summary: string;
    // 运行时会影响外部（写 PLC 等），试跑时不运行。
    side_effects: boolean;
    inputs: PortInfo[];
    outputs: PortInfo[];
    params: ParamInfo[];
}

export interface BackendInfo {
    name: string;
    version: string;
    license: string;
    summary: string;
    priority: number;
    available: boolean;
}

export interface CameraDriverInfo {
    name: string;
    version: string;
    license: string;
    summary: string;
    available: boolean;
}

export interface Registry {
    operators: OperatorInfo[];
    backends: BackendInfo[];
    camera_drivers: CameraDriverInfo[];
}

// 3.4 工位文件。content 是文件内容（键的顺序同文件），不是合法的 JSON 时为 null、text 是原文。
export interface StationFileInfo {
    path: string;
    revision: string;
    content: unknown;
    text: string | null;
    problem: RunError | null;
}

// 3.5 工位的流程。shared_with：还有哪些工位用同一个流程文件。
export interface FlowFileInfo {
    station: string;
    path: string;
    shared_with: string[];
    revision: string;
    content: unknown;
    text: string | null;
}

// 3.5 保存（替换、新建）流程的回复。backup：旧文件的备份（相对数据目录），新建时为 null。
export interface FlowSaved {
    revision: string;
    backup: string | null;
    shared_with: string[];
}

// 3.7 锁。锁属于一次登录：同一个人在两个页面上登录也算两个人。
export interface LockInfo {
    target: "flow" | "station_file";
    path: string;
    stations: string[];
    user: string;
    client: string;
    acquired_at: string;
    expires_at: string;
}

// 3.6 运行
export type RunStateName = "stopped" | "starting" | "running" | "stopping";
export type StationStateName = "stopped" | "waiting_camera" | "running" | "reconnecting";

export interface TimingSummary {
    mean: number;
    p50: number;
    p95: number;
    max: number;
}

export interface StationStats {
    elapsed_sec: number;
    cycles: number;
    pass_count: number;
    fail_count: number;
    none_count: number;
    error_count: number;
    dropped_frames: number;
    reconnect_count: number;
    camera_error_count: number;
    timing_count: number;
    flow_ms: TimingSummary;
    latency_ms: TimingSummary;
    rate_per_sec: number;
    saved_images: number;
    save_dropped: number;
}

export interface StationRun {
    id: string;
    state: StationStateName;
    camera_message: string;
    total: StationStats;
}

export interface RunError {
    code: string;
    message: string;
    time?: string;
}

export interface RunState {
    state: RunStateName;
    started_at: string | null;
    started_by: string | null;
    last_error: RunError | null;
    stations: StationRun[];
}
