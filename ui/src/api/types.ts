// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 检测服务接口（docs/api/service-api.md）里界面用到的 JSON。字段名照接口文档原样。

import type { CycleMessage, OutputValue } from "../live/messages";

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

// 3.26：一个账号，不带密码。
export interface UserInfo {
    name: string;
    role: Role;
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
    needs_stop?: boolean;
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

// 3.3 找到的相机。problem 不是 null 时现在打不开：FailedPrecondition 是驱动或权限不对，Unavailable 是被别的
// 程序占着，其它的看 message。
export interface CameraDevice {
    id: string;
    vendor: string;
    model: string;
    serial: string;
    transport: string; // gige、usb3、cxp、cl、clhs、other、sim
    address: string; // 网口相机的 IP，没有时为空
    problem: RunError | null;
}

export interface CameraDriverDevices {
    name: string;
    available: boolean;
    error: RunError | null;
    cameras: CameraDevice[];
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

// 3.30 运行中改参数。value 为 null 表示从流程文件里去掉这一项，用默认值。
export interface FlowParamChange {
    node: string;
    param: string;
    value: unknown;
}

export interface FlowParamsApplied {
    station: string;
    from_seq: number;
}

export interface FlowParamsSaved {
    revision: string;
    backup: string | null;
    shared_with: string[];
    applied: FlowParamsApplied[];
}

// 3.7 锁。锁属于一次登录：同一个人在两个页面上登录也算两个人。每次锁定有唯一编号 id。
export interface LockInfo {
    id: string;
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
    missed_triggers: number; // 没拍成的拍照信号（3.27）
    timing_count: number;
    flow_ms: TimingSummary;
    latency_ms: TimingSummary;
    rate_per_sec: number;
    saved_images: number;
    save_dropped: number;
}

// 3.6 几台相机的工位里一台相机的状态。input 是相机名，也是流程输入的名字。
export interface CameraRun {
    input: string;
    state: StationStateName;
    message: string;
}

// 3.6 接线触发时按到达时间凑图的情况，单位毫秒。停止以后保留到下次开始，还没量到的为 null。
export interface Pairing {
    window_ms: number; // 工位文件里的 pair_window_ms
    min_interval_ms: number | null; // 同一台相机前后两张最短隔多少
    max_offset_ms: number | null; // 凑成的一件里，几张图到达时间最多差多少
}

export interface StationRun {
    cameras?: CameraRun[]; // 几台相机的工位才有
    pairing?: Pairing | null; // 同上；不是接线触发时为 null
    id: string;
    state: StationStateName;
    camera_message: string;
    // 什么时候拍：camera 是相机自己出图或者接线触发，command 是等信号（3.27）。
    trigger: "camera" | "command";
    // command 时，读的那一刻能不能收信号；camera 时为 null。
    trigger_ready: boolean | null;
    total: StationStats;
    // 用模型的节点这次运行实际用的推理后端；没在运行时为空。
    backends: { node: string; backend: string }[];
    // 正在跑的流程文件版本（3.6、3.30）；没在运行时为 null。
    flow_revision?: string | null;
}

// 3.31 调曝光：曝光或者增益。相机没写明上限、下限时为 null；step 为 0 表示连续。auto 不是 Off 时相机自己在调。
export interface TuneItem {
    feature: string;
    value: number;
    min: number | null;
    max: number | null;
    step: number;
    unit: string;
    auto_feature: string | null;
    auto: string | null;
}

// 相机没有这一项时为 null。几台相机的工位才有 input。
export interface CameraTune {
    id: string;
    station: string;
    input?: string;
    idle_sec: number;
    exposure: TuneItem | null;
    gain: TuneItem | null;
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

// 3.8 几台相机的工位，一件里一台相机的图。offset_ms 是比最早到的那张晚多少毫秒。
export interface PartImage {
    input: string;
    frame_id: number;
    offset_ms: number;
    width: number;
    height: number;
    channels: number;
    depth: string;
}

// 3.8 工位留着的一帧（从新到旧列出）。停止运行以后还能取，直到下次开始运行。
export interface FrameInfo {
    images?: PartImage[]; // 几台相机的工位才有，外面的字段是主相机的
    seq: number;
    frame_id: number;
    time: string;
    width: number;
    height: number;
    channels: number;
    depth: string;
}

// 3.13 列表不带流程输出。
export interface RecordSummary extends Omit<
    CycleMessage,
    "type" | "outputs" | "trigger_id" | "images"
> {
    images?: PartImage[] | null; // 几台相机的工位才有；图没存或已经删了时为 null
    id: number;
    image: Pick<FrameInfo, "width" | "height" | "channels" | "depth"> | null;
}
export interface RecordDetail extends RecordSummary {
    outputs: CycleMessage["outputs"];
}

// 3.14 只有 GET 带逐件结果。
export interface ReplayRow {
    record: number;
    before: CycleMessage["outcome"];
    after: CycleMessage["outcome"];
    error: RunError | null;
}
export interface Replay {
    id: number;
    station: string;
    state: "running" | "done" | "failed" | "cancelled";
    total: number;
    done: number;
    skipped: number;
    changed: number;
    errors: number;
    started_at: string;
    finished_at: string | null;
    error: RunError | null;
    results?: ReplayRow[];
}

// 证书给人看的内容。sha256 是 64 个小写的十六进制字符；pem 里没有私钥。
export interface CertificateInfo {
    subject: string;
    issuer: string;
    self_signed: boolean;
    names: string[];
    not_before: string;
    not_after: string;
    sha256: string;
    pem: string;
}

// 3.29 网页和接口的加密。http：打开加密以后，别的电脑还能不能用 http://。
export type HttpAccess = "allow" | "redirect";
export interface HttpsSettings {
    enabled: boolean;
    port: number;
    http: HttpAccess;
}
export interface HttpsState extends HttpsSettings {
    supported: boolean;
    listen: string;
    running: boolean;
    error: string | null;
    certificate: (CertificateInfo & { source: "generated" | "imported" }) | null;
    suggested_names: string[];
}
// 换证书：生成一张，或者导入。
export type HttpsCertificateRequest =
    | { generate: { names: string[] } }
    | { import: { certificate: string; private_key: string; password: string } }
    | { import: { pkcs12: string; password: string } };

// 3.16 对接状态。没打开的为 null。
export type OpcUaSecurity = "none" | "optional" | "required";
export interface IntegrationState {
    config_error: string | null;
    opcua: {
        endpoint: string;
        sessions: number;
        error: string | null;
        security: OpcUaSecurity;
        rejected_clients: number; // 证书没被信任、连不上的客户端
    } | null;
    mes: {
        url: string;
        state: "idle" | "sending" | "retrying" | "unavailable";
        pending: number;
        sent: number;
        rejected: number;
        last_sent_at: string | null;
        last_error: { time: string; record: number; message: string } | null;
    } | null;
    plc: {
        address: string;
        connected: boolean;
        error: string | null;
        stations: PlcStation[];
    } | null;
}

// 一个工位在 PLC 里的寄存器。还没读到过触发号时 number、time 为 null。
export interface PlcStation {
    station: string;
    number: number | null;
    captured: number;
    done: number;
    result: number;
    time: string | null;
}

// 对接设置。content 里请求头的值都是 null；还没有文件时 revision、content 为 null，文件有错时只有 content 为 null。
export interface IntegrationConfig {
    path: string;
    revision: string | null;
    content: unknown;
    problem: RunError | null;
}

// MES 用的证书。problem：按这台电脑信任的证书机构通不过的原因，能通过时为 null。
export interface MesCertificate {
    certificate: CertificateInfo;
    trusted_by_system: boolean;
    problem: string | null;
}

// OPC UA 服务器自己的证书。
export interface OpcUaCertificate extends CertificateInfo {
    application_uri: string;
}

// 信任的客户端，和来连过、没被信任的客户端。
export interface OpcUaClient {
    certificate: CertificateInfo;
    application_uri: string;
    time: string;
}
export interface OpcUaClients {
    trusted: OpcUaClient[];
    rejected: OpcUaClient[];
}

// 测试消息的结果。message：没收下的原因，收下时为 null。
export interface MesTestResult {
    outcome: "accepted" | "rejected" | "failed";
    elapsed_ms: number;
    message: string | null;
}

// 3.18 模型库里的一个模型。
export interface ModelMeta {
    name: string;
    task: string;
    architecture: string;
    license: string;
    source?: string;
    input_width: number;
    input_height: number;
    classes?: string[];
}
export interface ModelInfo {
    name: string;
    // model.onnx 的绝对路径，分隔符是 /。
    path: string;
    meta: ModelMeta | null; // 用不了时为 null，原因在 problem
    problem: { code: string; message: string } | null;
    // 只能用来开发测试，不能交付。
    evaluation_only: boolean;
    suggested_threshold: number | null;
    can_continue: boolean;
    size_bytes: number;
    time: string;
    used_by: string[];
}
// 单个模型另带训练报告的全文，没有时为 null。
export interface ModelDetail extends ModelInfo {
    report: Record<string, unknown> | null;
}

// 3.32：一个 Python 脚本。problem 不为 null 时不能用（bad_script），或者用的不是现在这个文件（not_loaded）。
export interface PythonOperator {
    name: string;
    op: string; // 算子名：python.<name>
    label: string; // 脚本有错时为空
    revision: string;
    problem: {
        code: "bad_script" | "not_loaded";
        message: string;
        line: number | null;
    } | null;
    size_bytes: number;
    time: string;
    used_by: string[];
    running_old: string[]; // 正在运行、用的还是改以前的脚本的工位
}

export interface PythonState {
    // unavailable：安装时没勾“Python 算子”；broken：运行环境起不来，原因在 error。
    state: "ready" | "unavailable" | "broken";
    error: { code: string; message: string } | null;
    versions: { python?: string; numpy?: string; opencv?: string | null };
    dir: string;
    operators: PythonOperator[];
    packages: PythonPackage[]; // 管理员另外装的，软件自带的不在里面
}

export interface PythonPackage {
    name: string;
    version: string;
    file: string; // 装它用的 .whl
    size_bytes: number;
}

export interface PythonSaved {
    operator: PythonOperator;
    backup: string | null;
    // 端口或者参数和原来的不一样，用着它的流程要打开看一眼。
    interface_changed: boolean;
}

// 3.28 字模库里的一个字模文件：教字模读文字（read.ocr_font）用。
export interface FontInfo {
    name: string;
    // 绝对路径，分隔符是 /。
    path: string;
    revision: string;
    // 一共几个样子；chars 是教过哪些字，不重复。文件用不了时是 0 个，原因在 problem。
    glyphs: number;
    chars: string[];
    problem: { code: string; message: string } | null;
    size_bytes: number;
    time: string;
    used_by: string[];
}
// 教过的一个样子：20×28 的小图，每行 20 个十六进制数，0 是背景，f 是笔画。
export interface FontGlyph {
    char: string;
    pixels: string[];
    aspect: number;
    top: number;
    bottom: number;
}
export interface FontContent {
    format: "openinspect.ocr_font";
    version: 1;
    name: string;
    glyphs: FontGlyph[];
}

// 3.17 传上来的大文件，按编号用一次。
export interface UploadInfo {
    id: string;
    name: string;
    size_bytes: number;
    uploaded_by: string;
    time: string;
}

// 3.19 训练环境。只装在训练电脑上，工控机是 unavailable。
export interface TrainingEnvironment {
    state: "unavailable" | "not_installed" | "ready" | "outdated" | "broken";
    error: { code: string; message: string } | null;
    dir: string;
    free_bytes: number;
    versions: Record<string, string>;
    devices: { id: string; name: string; memory_bytes: number | null }[];
    // 装的是显卡版，但显卡用不上的原因（英文原文）。
    gpu_error: string | null;
    source: string | null;
}

export type DownloadSource = "official" | "china";
export interface TrainingSetupRequest {
    dir?: string; // 不写时用默认的位置
    source: DownloadSource;
    proxy: string | null;
}
// 只检查时给出的：装之前先让用户看清楚。
export interface TrainingSetupCheck {
    gpus: {
        name: string;
        driver: string;
        usable: boolean;
        problem: "driver_too_old" | "not_supported" | null;
    }[];
    device: "cuda" | "cpu";
    free_bytes: number;
    needed_bytes: number;
    network: "ok" | "failed";
    network_error: string | null;
}

// 3.25 显卡加速。
export interface Acceleration {
    state: "unavailable" | "no_gpu" | "not_installed" | "outdated" | "broken" | "off" | "on";
    error: { code: string; message: string } | null;
    gpu: {
        name: string;
        driver: string;
        problem: "driver_too_old" | "not_supported" | null;
    } | null;
    runtime: { version: string; installed_by: string; installed_at: string } | null;
    package: {
        version: string;
        file: string;
        size_bytes: number;
        sha256: string;
        urls: { source: DownloadSource; url: string }[];
        license: { name: string; url: string };
    } | null;
    check_needed: boolean;
    cache_bytes: number;
}

export interface GpuCheckRequest {
    model?: string; // 不写时只看显卡能不能用
    images?: { samples?: number[]; records?: number[] };
    runs?: number;
    minutes?: number;
}
export interface GpuCheckStep {
    id: "gpu" | "runtime" | "compute" | "load" | "compare" | "speed";
    state: "pending" | "running" | "ok" | "failed" | "skipped";
    error: { code: string; reason?: string; message: string } | null;
}
export interface GpuCheckTiming {
    mean: number;
    p50: number;
    p95: number;
    max: number;
}
export interface GpuCheck {
    id: number;
    state: "running" | "passed" | "failed" | "cancelled";
    request: GpuCheckRequest;
    started_by: string;
    started_at: string;
    finished_at: string | null;
    progress: { fraction: number; remaining_sec: number | null };
    steps: GpuCheckStep[];
    environment: {
        service_version: string;
        os: string;
        gpu: string | null;
        driver: string | null;
        runtime: string | null;
    } | null;
    load: { compile_ms: number; cached_ms: number } | null;
    // 检测、分割没有 max_map_diff；缺陷检测只有它和 max_score_diff。
    compare: {
        reference: string;
        images: number;
        generated: boolean;
        targets: number | null;
        unmatched: number | null;
        max_box_diff_px: number | null;
        max_score_diff: number | null;
        max_map_diff: number | null;
    } | null;
    speed: { runs: number; gpu_ms: GpuCheckTiming; cpu_ms: GpuCheckTiming } | null;
}

// 3.20 数据集：标好的训练图片，或者良品图加可选的缺陷图。
export type DatasetKind = "labeled" | "good_defect";
export interface DatasetProblem {
    code: string;
    file: string | null;
    line: number | null;
    message: string;
}
export interface DatasetInfo {
    name: string;
    kind: DatasetKind;
    // 在界面里标过，标注以服务存的为准，只能再放图片。
    labeled_here: boolean;
    // unchecked：还没检查，或者检查以后文件又变了。
    state: "unchecked" | "checking" | "ready" | "invalid";
    size_bytes: number;
    time: string;
    // 检查的结果，没检查过为 null。good_defect 只有 images、good_images、defect_images。
    summary: {
        images: number;
        good_images: number;
        defect_images?: number;
        skipped_images?: number;
        has_polygons?: boolean;
        classes?: { name: string; objects: number; images: number }[];
    } | null;
    problem_count: number;
    // 只有单个数据集才带，最多 100 条。
    problems?: DatasetProblem[];
}

// 3.23 标注。坐标是原图（按 EXIF 转正以后）的像素。
export interface LabelObject {
    class_id: number;
    // 左、上、宽、高。
    box: [number, number, number, number];
    // 每个是 x1, y1, x2, y2, …；只画了框的是空数组。
    polygons: number[][];
}
export interface LabelClass {
    id: number;
    name: string;
    objects: number;
}
// suggested：自动标过，等人确认；missing：标过，但是图不在了。
export type LabelImageState = "labeled" | "unlabeled" | "suggested" | "missing";
export interface DatasetImages {
    revision: string; // 类别的版本
    classes: LabelClass[];
    images: { path: string; state: LabelImageState; objects: number }[];
}
export interface ImageLabels {
    path: string;
    state: LabelImageState;
    revision: string;
    width: number | null;
    height: number | null;
    // score：自动标的有多大把握（0~1），人标的为 null。
    objects: (LabelObject & { score: number | null })[];
}

// 3.24 标注助手。
export interface AssistantStatus {
    state: "off" | "starting" | "ready";
    model: string | null;
    can_find: boolean;
    device: string | null;
    started_by: string | null;
    // 上次没起来、中途出错退出的原因。
    error: { code: string; reason?: string; message: string } | null;
}
// 看图的哪一块，null 是整张图。
export interface AssistantView {
    dataset: string;
    image: string;
    region: LabelObject["box"] | null;
}
export interface Outline {
    box: LabelObject["box"];
    polygons: number[][];
    score: number;
}

// 3.21 训练和转换能用的公开权重。
export interface WeightsInfo {
    id: string;
    // init 是训练的初始权重，convert 能直接转成模型，annotate 是标注助手用的。
    use: "init" | "convert" | "annotate";
    tasks: string[];
    variant: string | null;
    license: string;
    evaluation_only: boolean;
    // 要自己向发布方申请、下载，再从文件导入；导入前要同意 license_url 上的许可证。
    gated?: boolean;
    license_url?: string;
    url: string; // 发布页
    download_url: string; // 要下的那个文件
    size_bytes: number | null;
    state: "missing" | "ready";
}

// 3.22 训练任务：检查数据集、下载权重、转换、训练都是在后台跑的任务，同一时间只跑一个。
export type TrainingJobKind =
    "check_dataset" | "fetch_weights" | "convert" | "train" | "install" | "prelabel";
export interface TrainingJob {
    id: number;
    kind: TrainingJobKind;
    state: "running" | "done" | "failed" | "cancelled" | "interrupted";
    request: Record<string, unknown>;
    started_by: string;
    started_at: string;
    finished_at: string | null;
    stage: string | null;
    // 知道什么写什么。
    progress: {
        fraction?: number;
        remaining_sec?: number;
        epoch?: number;
        epochs?: number;
        done_bytes?: number;
        total_bytes?: number;
    } | null;
    stopping: boolean;
    error: { code: string; reason?: string; message: string } | null;
    result: Record<string, unknown> | null;
    // 只有单个训练任务才带：每轮一条，缺陷检测是 step。
    history?: { epoch?: number; step?: number; loss?: number | null; val_ap50?: number | null }[];
}

// 训练的选项。
export interface TrainOptions {
    batch_size: number;
    val_ratio: number;
    seed: number;
    device: string;
    // 检测、分割才有的
    epochs: number;
    lr: number;
    flip: boolean;
    val_dataset: string | null;
    // 缺陷检测才有的
    max_steps: number;
    size: number;
}

export interface TrainRequest {
    kind: "train";
    model: string;
    task: "detect" | "segment" | "anomaly";
    variant: string;
    dataset: string;
    // 缺陷检测不写
    init?: { weights: string } | { model: string };
    // 没写的用默认值；写了这种任务没有的，服务不收。
    options: Partial<TrainOptions>;
}

// 自动标：没标的图都标一遍，结果等人确认。
export interface PrelabelRequest {
    kind: "prelabel";
    dataset: string;
    // 每个类别一个英文的叫法。
    prompts: { class_id: number; text: string }[];
    threshold: number;
}

export type TrainingJobRequest =
    | TrainRequest
    | PrelabelRequest
    | { kind: "check_dataset"; dataset: string }
    | {
          kind: "fetch_weights";
          weights: string;
          upload?: string;
          accept_evaluation_only: boolean;
          accept_license?: boolean; // gated 的权重要写 true
      }
    | {
          kind: "convert";
          model: string;
          variant: string;
          // weights 和 upload 写一个；用 upload 时 license、source 必填。
          weights?: string;
          upload?: string;
          license?: string;
          source?: string;
          accept_evaluation_only: boolean;
      };

// 3.12 样图：只在服务的内存里，最多 16 张，服务重启就没了。
export interface SampleInfo {
    id: number;
    name: string;
    width: number;
    height: number;
    channels: number;
    depth: string;
    uploaded_by: string;
    time: string;
}

// 3.11 试跑用哪张图：这个工位留着的一帧，样图或运行记录。
export type TryImageRef =
    | { samples: Record<string, number> }
    | { frame: number }
    | { sample: number }
    | { record: number };

export interface TryRequest {
    // 要试的流程（可以是还没保存的）；不带时跑磁盘上的流程文件。
    content?: unknown;
    image: TryImageRef;
    // 不用服务留着的流程，重新加载（模板图、模型换过了）。
    reload?: boolean;
}

// ok 跑完；error 这个节点出错；not_run 前面有节点出错，没跑到；skipped 试跑时不运行（对外输出的节点，
// 或者要用到它们输出的节点）。
export type TryNodeState = "ok" | "error" | "not_run" | "skipped";

export interface TryNodeResult {
    input?: string | null; // 输出画在哪台相机的图上：没有这一项是一台相机的工位，null 是哪台都不算
    id: string;
    op: string;
    state: TryNodeState;
    elapsed_ms: number | null;
    error: RunError | null;
    // 这个节点的全部输出端口，键是端口名。
    outputs: Record<string, OutputValue>;
}

export interface TryResult {
    // 请求里的 frame、sample 或 record，加上图的尺寸。
    image: {
        images?: (Omit<PartImage, "offset_ms" | "frame_id"> & { sample?: number })[];
        frame?: number;
        sample?: number;
        record?: number;
        width: number;
        height: number;
        channels: number;
        depth: string;
    };
    // 用的是服务留着的、加载好的流程。
    reused: boolean;
    load_ms: number;
    total_ms: number;
    // 跑的时候出错（照样返回 200）；node 是出错的节点，没有对应的节点时不写。
    error: { code: string; message: string; node?: string } | null;
    // 按流程里 nodes 的顺序。
    nodes: TryNodeResult[];
}
