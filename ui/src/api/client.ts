// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// HTTP 接口（docs/api/service-api.md 第 2、3 节）和登录令牌。
//
// 令牌放在 sessionStorage：刷新页面不用重新登录；每个标签页各是一次登录（接口文档：锁属于一次登录），
// 关掉标签页就没了。服务说令牌过期或不认识时清掉令牌，通知 onTokenRejected 的监听者。

import { type DecodedImage, decodeImage } from "../live/oiim";
import { ApiError, isTokenRejected, toApiError } from "./errors";
import type {
    Acceleration,
    AssistantStatus,
    AssistantView,
    CameraDriverDevices,
    CameraTune,
    DatasetImages,
    DatasetInfo,
    DatasetKind,
    FlowFileInfo,
    FlowParamChange,
    FlowParamsSaved,
    FontContent,
    FontInfo,
    FlowSaved,
    FrameInfo,
    GpuCheck,
    GpuCheckRequest,
    HttpsCertificateRequest,
    HttpsSettings,
    HttpsState,
    ImageLabels,
    IntegrationConfig,
    IntegrationState,
    LabelClass,
    LabelObject,
    RecordDetail,
    RecordSummary,
    Replay,
    LockInfo,
    LoginResult,
    Me,
    MesCertificate,
    MesTestResult,
    ModelDetail,
    ModelInfo,
    OpcUaCertificate,
    OpcUaClient,
    OpcUaClients,
    Outline,
    PythonOperator,
    PythonSaved,
    PythonState,
    Registry,
    Role,
    RunState,
    SampleInfo,
    ServiceInfo,
    StationFileInfo,
    TrainingEnvironment,
    TrainingSetupCheck,
    TrainingSetupRequest,
    TrainingJob,
    TrainingJobRequest,
    TryRequest,
    TryResult,
    UploadInfo,
    UserInfo,
    WeightsInfo,
} from "./types";

const API_ROOT = "/api/v1";
const TOKEN_KEY = "openinspect.token";

function readStoredToken(): string | null {
    try {
        return sessionStorage.getItem(TOKEN_KEY);
    } catch {
        return null;
    }
}

let token: string | null = readStoredToken();
const tokenListeners = new Set<() => void>();
const rejectListeners = new Set<(e: ApiError) => void>();

export function getToken(): string | null {
    return token;
}

export function setToken(value: string | null): void {
    if (value === token) return;
    token = value;
    try {
        if (value === null) sessionStorage.removeItem(TOKEN_KEY);
        else sessionStorage.setItem(TOKEN_KEY, value);
    } catch {
        // 存不了（比如浏览器禁用了存储）就只在这个页面里有效。
    }
    for (const listener of tokenListeners) listener();
}

// 给 React 的 useSyncExternalStore 用。
export function subscribeToken(listener: () => void): () => void {
    tokenListeners.add(listener);
    return () => tokenListeners.delete(listener);
}

export function onTokenRejected(listener: (e: ApiError) => void): () => void {
    rejectListeners.add(listener);
    return () => rejectListeners.delete(listener);
}

// 正文：JSON，或者原样发的文件（上传样图）。
type Body = { json: unknown } | { file: Blob } | null;

function parseJson(text: string): unknown {
    if (text === "") return null;
    try {
        return JSON.parse(text);
    } catch {
        return null;
    }
}

// 发请求；不成功时按接口文档的出错格式抛 ApiError，服务说令牌不行时清掉令牌。
async function send(
    method: "GET" | "POST" | "PUT" | "DELETE",
    path: string,
    body: Body,
    extraHeaders: Record<string, string>,
    accept: string,
): Promise<Response> {
    const headers: Record<string, string> = { Accept: accept, ...extraHeaders };
    let payload: string | Blob | null = null;
    if (body !== null && "json" in body) {
        headers["Content-Type"] = "application/json";
        payload = JSON.stringify(body.json);
    } else if (body !== null) {
        // 浏览器按 Blob 的大小带 Content-Length，不会分块发（服务不收分块的正文，3.12）。
        headers["Content-Type"] = "application/octet-stream";
        payload = body.file;
    }
    const sent = token;
    if (sent !== null && headers.Authorization === undefined) {
        headers.Authorization = `Bearer ${sent}`;
    }
    let res: Response;
    try {
        res = await fetch(API_ROOT + path, { method, headers, body: payload, cache: "no-store" });
    } catch {
        throw new ApiError(0, "Unavailable", "", "cannot reach the service");
    }
    if (!res.ok) {
        const json = parseJson(await res.text().catch(() => ""));
        const error = toApiError(res.status, json, res.headers.get("Retry-After"));
        if (headers.Authorization === `Bearer ${sent}`) checkRejected(error, sent);
        throw error;
    }
    return res;
}

// 只处理这次请求带的当前令牌：先通知监听者（让界面决定是否暂存未保存草稿），再清掉令牌。
function checkRejected(error: ApiError, sent: string | null): void {
    if (sent === null || sent !== token || !isTokenRejected(error)) return;
    for (const listener of rejectListeners) listener(error);
    setToken(null);
}

// 3.17：传一个大文件。fetch 看不到传了多少，所以用 XMLHttpRequest；progress 是传完的字节数。
function upload(
    file: Blob,
    name: string,
    progress: (sent: number) => void,
    signal: AbortSignal,
): Promise<UploadInfo> {
    return new Promise((resolve, reject) => {
        signal.throwIfAborted();
        const xhr = new XMLHttpRequest();
        const sent = token;
        xhr.open("POST", `${API_ROOT}/uploads?name=${encodeURIComponent(name)}`);
        xhr.setRequestHeader("Accept", "application/json");
        xhr.setRequestHeader("Content-Type", "application/octet-stream");
        if (sent !== null) xhr.setRequestHeader("Authorization", `Bearer ${sent}`);
        xhr.upload.onprogress = (e) => progress(e.loaded);
        xhr.onload = () => {
            const json = parseJson(xhr.responseText);
            if (xhr.status === 200) {
                resolve((json as { upload: UploadInfo }).upload);
                return;
            }
            const error = toApiError(xhr.status, json, null);
            checkRejected(error, sent);
            reject(error);
        };
        xhr.onerror = () =>
            reject(new ApiError(0, "Unavailable", "", "the connection broke while uploading"));
        xhr.onabort = () => reject(signal.reason as Error);
        const abort = () => xhr.abort();
        signal.addEventListener("abort", abort);
        xhr.onloadend = () => signal.removeEventListener("abort", abort);
        xhr.send(file);
    });
}

async function request<T>(
    method: "GET" | "POST" | "PUT" | "DELETE",
    path: string,
    body?: unknown,
    extraHeaders: Record<string, string> = {},
): Promise<T> {
    const res = await send(
        method,
        path,
        body === undefined ? null : { json: body },
        extraHeaders,
        "application/json",
    );
    return parseJson(await res.text().catch(() => "")) as T;
}

// 取二进制的图（第 5 节）并解开。格式不对时抛 ImageFormatError。
async function requestImage(path: string, method: "GET" | "POST" = "GET"): Promise<DecodedImage> {
    const res = await send(method, path, null, {}, "application/octet-stream");
    let buffer: ArrayBuffer;
    try {
        buffer = await res.arrayBuffer();
    } catch {
        throw new ApiError(0, "Unavailable", "", "the connection broke while reading the image");
    }
    return decodeImage(buffer);
}

// 取一个文件；连接中途断了时抛 ApiError。
async function requestFile(path: string, accept: string): Promise<Blob> {
    const res = await send("GET", path, null, {}, accept);
    try {
        return await res.blob();
    } catch {
        throw new ApiError(0, "Unavailable", "", "the connection broke while downloading");
    }
}

function datasetUrl(name: string, what: string, path?: string): string {
    const url = `/training/datasets/${encodeURIComponent(name)}/${what}`;
    return path === undefined ? url : `${url}?path=${encodeURIComponent(path)}`;
}

const pythonPath = (name: string) => `/python/operators/${encodeURIComponent(name)}`;

function tuneUrl(station: string, id: string): string {
    return `/stations/${encodeURIComponent(station)}/camera/tune/${encodeURIComponent(id)}`;
}

// 名字放在查询参数里：它可以有 /，也可以是 ..。
const userPath = (name: string) => `/users?name=${encodeURIComponent(name)}`;

export const api = {
    info: () => request<ServiceInfo>("GET", "/info"),
    me: () => request<Me>("GET", "/auth/me"),
    registry: () => request<Registry>("GET", "/registry"),
    run: () => request<RunState>("GET", "/run"),
    integration: () => request<IntegrationState>("GET", "/integration"),
    // 3.16 对接设置，要 admin。revision 是读到的版本，还没有文件时为 null；别人改过时 412。存了马上生效。
    // 请求头的值写 null 表示沿用存着的。
    integrationConfig: () => request<IntegrationConfig>("GET", "/integration/config"),
    saveIntegrationConfig: (content: unknown, revision: string | null) =>
        request<{ revision: string; backup: string | null }>(
            "PUT",
            "/integration/config",
            { content },
            revision === null ? { "If-None-Match": "*" } : { "If-Match": `"${revision}"` },
        ),
    // 真的给 MES 发一条测试消息，等到有结果才返回（最多等 content 里的 timeout_ms）。
    testMes: (content: unknown) =>
        request<MesTestResult>("POST", "/integration/mes/test", { content }),
    // 连上 MES 看它用的是哪张证书，不发数据（最多等 10 秒）。连不上时 503 mes_unreachable。
    mesCertificate: (url: string) =>
        request<MesCertificate>("POST", "/integration/mes/certificate", { url }),
    // OPC UA 服务器的证书；重新生成和不再信任一个客户端都会重启 OPC UA 服务器。
    opcUaCertificate: () => request<OpcUaCertificate>("GET", "/integration/opcua/certificate"),
    renewOpcUaCertificate: () =>
        request<OpcUaCertificate>("POST", "/integration/opcua/certificate"),
    opcUaClients: () => request<OpcUaClients>("GET", "/integration/opcua/clients"),
    trustOpcUaClient: (client: { sha256: string } | { certificate: string }) =>
        request<OpcUaClient>("POST", "/integration/opcua/clients", client),
    distrustOpcUaClient: (sha256: string) =>
        request<null>("DELETE", `/integration/opcua/clients/${encodeURIComponent(sha256)}`),
    // 3.29 网页和接口的加密。改设置、换证书要 admin，马上生效。
    https: () => request<HttpsState>("GET", "/https"),
    saveHttps: (settings: HttpsSettings) => request<HttpsState>("PUT", "/https", settings),
    setHttpsCertificate: (body: HttpsCertificateRequest) =>
        request<HttpsState>("POST", "/https/certificate", body),
    // 3.3 重新查找接着的相机，可能要几秒。
    cameras: () => request<{ drivers: CameraDriverDevices[] }>("GET", "/cameras"),
    // 3.31：调曝光，要 engineer，要先停止运行。只改相机里的值，不改工位文件；放开时相机改回调之前的值。
    // 编号不在了（开始运行过、太久没有请求）时 404 tune_gone。
    openTune: (station: string, input: string | null) =>
        request<CameraTune>(
            "POST",
            `/stations/${encodeURIComponent(station)}/camera/tune`,
            input === null ? undefined : { input },
        ),
    setTune: (station: string, id: string, values: { exposure?: number; gain?: number }) =>
        request<CameraTune>("PUT", tuneUrl(station, id), values),
    // 拍一张。等不到图时 504 no_image，可以再要；相机断开时 503 camera_lost，这一次就没了。
    tuneShot: (station: string, id: string, maxSide: number) =>
        requestImage(`${tuneUrl(station, id)}/shot?max_side=${maxSide}`, "POST"),
    closeTune: (station: string, id: string) => request<null>("DELETE", tuneUrl(station, id)),
    stationFile: () => request<StationFileInfo>("GET", "/station-file"),
    // 3.4、3.7：替换工位文件，要先锁定（规则同 lockFlow）。If-Match 带读到的版本：别人改过时 412
    // revision_mismatch；运行中 409 running。要 engineer。
    lockStationFile: () => request<{ lock: LockInfo }>("POST", "/station-file/lock"),
    unlockStationFile: (id: string) =>
        request<null>("DELETE", `/station-file/lock?id=${encodeURIComponent(id)}`),
    saveStationFile: (content: unknown, revision: string) =>
        request<{ revision: string; backup: string | null }>(
            "PUT",
            "/station-file",
            { content },
            { "If-Match": `"${revision}"` },
        ),
    // 3.27：给一次拍照信号。收下就返回，不等拍完；不能拍时 409，原因另外推 trigger_missed。要 engineer。
    trigger: (station: string) =>
        request<{ station: string; trigger_id: number }>(
            "POST",
            `/stations/${encodeURIComponent(station)}/trigger`,
        ),
    // 流程文件不在时是 404 file_not_found，ApiError 的 body 里有 path 和 shared_with。
    flow: (station: string) =>
        request<FlowFileInfo>("GET", `/stations/${encodeURIComponent(station)}/flow`),

    // 3.7：锁定（不带 id）和按编号续期（带 id），每 30 秒续一次；别人锁着时是 409 locked，
    // ApiError 的 body 里有 lock；按编号续期时锁已不在为 409 lock_lost。
    // 按编号解锁：这一把已不在也返回 204，不动现在的锁；管理员带别人锁的编号可强制解锁。要 engineer。
    lockFlow: (station: string, id?: string) =>
        request<{ lock: LockInfo }>(
            "POST",
            `/stations/${encodeURIComponent(station)}/flow/lock${
                id === undefined ? "" : `?id=${encodeURIComponent(id)}`
            }`,
        ),
    unlockFlow: (station: string, id: string) =>
        request<null>(
            "DELETE",
            `/stations/${encodeURIComponent(station)}/flow/lock?id=${encodeURIComponent(id)}`,
        ),

    // 3.5：替换流程，要先锁定。If-Match 带读到的版本：别人改过时 412 revision_mismatch；运行中 409 running；
    // 服务加载不了时多为 400，能对应到节点时 ApiError 的 body.error.node 是那个节点。要 engineer。
    saveFlow: (station: string, content: unknown, revision: string) =>
        request<FlowSaved>(
            "PUT",
            `/stations/${encodeURIComponent(station)}/flow`,
            { content },
            { "If-Match": `"${revision}"` },
        ),
    // 3.5：新建流程文件（文件不在时），要先锁定。If-None-Match: *：文件已经在了（别人刚建好）时 412 file_exists。
    // 别的出错同 saveFlow。要 engineer。
    createFlow: (station: string, content: unknown) =>
        request<FlowSaved>(
            "PUT",
            `/stations/${encodeURIComponent(station)}/flow`,
            { content },
            { "If-None-Match": "*" },
        ),

    // 3.30：只改流程里几个参数的值，运行中也能改，下一件生效。要先锁定，带 If-Match。要 engineer。
    putFlowParams: (station: string, changes: readonly FlowParamChange[], revision: string) =>
        request<FlowParamsSaved>(
            "PUT",
            `/stations/${encodeURIComponent(station)}/flow/params`,
            { changes },
            { "If-Match": `"${revision}"` },
        ),

    // 3.11：试跑（只在停止运行时；别人正在试跑时 409 busy）。跑的时候出错照样返回 200，写在 error 里；
    // 加载不了时多为 400，能对应到节点时 ApiError 的 body.error.node 是那个节点。要 engineer。
    tryFlow: (station: string, body: TryRequest) =>
        request<TryResult>("POST", `/stations/${encodeURIComponent(station)}/flow/try`, body),

    startReplay: (
        station: string,
        content: unknown,
        records: { outcome: string[]; limit: number; from?: string; to?: string },
    ) =>
        request<{ replay: Replay }>(
            "POST",
            `/stations/${encodeURIComponent(station)}/flow/replay`,
            { content, records },
        ),
    replay: ({ station, id }: Replay) =>
        request<{ replay: Replay }>(
            "GET",
            `/stations/${encodeURIComponent(station)}/flow/replay/${id}`,
        ),
    cancelReplay: ({ station, id }: Replay) =>
        request<null>("DELETE", `/stations/${encodeURIComponent(station)}/flow/replay/${id}`),

    // 3.8：工位留着的帧，从新到旧；整张图缩小到长边不超过 maxSide（16~4096），换成 8 位。
    // 这一帧已经不在了时 404 frame_gone。
    frames: (station: string) =>
        request<{ frames: FrameInfo[] }>("GET", `/stations/${encodeURIComponent(station)}/frames`),
    frameImage: (station: string, seq: number, maxSide: number, input?: string) =>
        requestImage(
            `/stations/${encodeURIComponent(station)}/frames/${seq}/image?max_side=${maxSide}${inputQuery(input)}`,
        ),

    // 3.12：样图，从新到旧。上传的正文就是图片文件，最大 64 MiB（超过 413）；认不出来 400 bad_image，
    // 解出来太大 400 image_too_large。上传、删除要 engineer；样图不在了 404 sample_not_found。
    samples: () => request<{ samples: SampleInfo[] }>("GET", "/samples"),
    async uploadSample(file: Blob, name: string): Promise<SampleInfo> {
        const res = await send(
            "POST",
            `/samples?name=${encodeURIComponent(name)}`,
            { file },
            {},
            "application/json",
        );
        return (parseJson(await res.text().catch(() => "")) as { sample: SampleInfo }).sample;
    },
    deleteSample: (id: number) => request<null>("DELETE", `/samples/${id}`),
    sampleImage: (id: number, maxSide: number) =>
        requestImage(`/samples/${id}/image?max_side=${maxSide}`),

    // 3.17、3.18：模型库。导入前先把文件传上去；检查不通过时传上去的文件还在，改了名字不用重传。
    // 导入、下载、删除要 engineer；流程在用的模型不能删（409 model_in_use，ApiError 的 body 里有 used_by）。
    upload,
    deleteUpload: (id: string) => request<null>("DELETE", `/uploads/${encodeURIComponent(id)}`),
    models: () => request<{ models: ModelInfo[] }>("GET", "/models"),
    model: (name: string) =>
        request<{ model: ModelDetail }>("GET", `/models/${encodeURIComponent(name)}`),
    importModel: (name: string, files: Record<string, string>) =>
        request<{ model: ModelInfo }>("POST", "/models", { name, files }),
    deleteModel: (name: string) => request<null>("DELETE", `/models/${encodeURIComponent(name)}`),
    // 下载模型的一个文件。
    modelFile: (name: string, file: string) =>
        requestFile(
            `/models/${encodeURIComponent(name)}/files/${encodeURIComponent(file)}`,
            "application/octet-stream",
        ),

    // 3.28：字模库。存、删要 engineer，不用先锁定：存的时候带读到的版本，别人改过时 412 revision_mismatch；
    // 新建时 revision 写 null，已有同名的 412 file_exists。工位的流程在用的不能删（409 font_in_use）。
    fonts: () => request<{ fonts: FontInfo[] }>("GET", "/fonts"),
    // 文件用不了时 content 为 null，原因在 font.problem。
    font: (name: string) =>
        request<{ font: FontInfo; content: FontContent | null }>(
            "GET",
            `/fonts/${encodeURIComponent(name)}`,
        ),
    saveFont: (name: string, content: FontContent, revision: string | null) =>
        request<{ font: FontInfo; backup: string | null }>(
            "PUT",
            `/fonts/${encodeURIComponent(name)}`,
            { content },
            revision === null ? { "If-None-Match": "*" } : { "If-Match": `"${revision}"` },
        ),
    deleteFont: (name: string) => request<null>("DELETE", `/fonts/${encodeURIComponent(name)}`),

    // 3.32：Python 算子。看脚本、日志要 engineer，存、删要 admin；版本的规矩同字模。脚本有错时 400 bad_script，
    // ApiError 的 body.error 里有 line 和 traceback。
    python: () => request<PythonState>("GET", "/python"),
    // 不是 UTF-8 的文件 source 为 null。
    pythonOperator: (name: string) =>
        request<{ operator: PythonOperator; source: string | null }>("GET", pythonPath(name)),
    savePythonOperator: (name: string, source: string, revision: string | null) =>
        request<PythonSaved>(
            "PUT",
            pythonPath(name),
            { source },
            revision === null ? { "If-None-Match": "*" } : { "If-Match": `"${revision}"` },
        ),
    deletePythonOperator: (name: string) => request<null>("DELETE", pythonPath(name)),
    pythonLog: (name: string, tail: number) =>
        request<{ lines: string[]; truncated: boolean }>(
            "GET",
            `${pythonPath(name)}/log?tail=${tail}`,
        ),
    // 装、删脚本用的别的包，要 admin。uploads 是传好的 .whl 的编号，要么都装上，要么都不装。
    installPackages: (uploads: string[]) =>
        request<PythonState>("POST", "/python/packages", { uploads }),
    removePackage: (name: string) =>
        request<null>("DELETE", `/python/packages/${encodeURIComponent(name)}`),

    // 3.19~3.22：训练电脑上的训练环境、数据集、权重和任务。没装的电脑上除了 training 和 jobs 都是
    // 409 training_unavailable。有别的任务在跑时开始不了（409 job_running）。
    training: () => request<TrainingEnvironment>("GET", "/training"),
    // 装训练环境要管理员。只检查时什么都不改，要连一下下载的网站，最多十几秒。
    checkTrainingSetup: (body: TrainingSetupRequest) =>
        request<{ check: TrainingSetupCheck }>("POST", "/training/env", {
            ...body,
            check_only: true,
        }),
    installTraining: (body: TrainingSetupRequest) =>
        request<{ job: TrainingJob }>("POST", "/training/env", body),
    removeTraining: () => request<null>("DELETE", "/training/env"),
    datasets: () => request<{ datasets: DatasetInfo[] }>("GET", "/training/datasets"),
    dataset: (name: string) =>
        request<{ dataset: DatasetInfo }>("GET", `/training/datasets/${encodeURIComponent(name)}`),
    createDataset: (name: string, kind: DatasetKind) =>
        request<{ dataset: DatasetInfo }>("POST", "/training/datasets", { name, kind }),
    // path 是在数据集里的路径，用 / 分隔；同一个路径再传就换掉。
    async putDatasetFile(name: string, path: string, file: Blob): Promise<void> {
        await send("PUT", datasetUrl(name, "files", path), { file }, {}, "application/json");
    },
    deleteDataset: (name: string) =>
        request<null>("DELETE", `/training/datasets/${encodeURIComponent(name)}`),
    // 数据集里的一张图，文件原样。
    datasetFile: (name: string, path: string) =>
        requestFile(datasetUrl(name, "files", path), "image/*, application/octet-stream"),

    // 3.25：显卡加速。开关、装运行库要管理员，检查要工程师；没装这个组件的电脑上 state 是 unavailable。
    acceleration: () => request<Acceleration>("GET", "/acceleration"),
    setAcceleration: (enabled: boolean) =>
        request<Acceleration>("PUT", "/acceleration", { enabled }),
    // 先把 NVIDIA 的文件传上去；用户在界面上同意了许可协议才能调用。
    installRuntime: (upload: string) =>
        request<Acceleration>("POST", "/acceleration/runtime", { upload, accept_license: true }),
    removeRuntime: () => request<null>("DELETE", "/acceleration/runtime"),
    gpuCheck: () => request<{ check: GpuCheck | null }>("GET", "/acceleration/check"),
    startGpuCheck: (body: GpuCheckRequest) =>
        request<{ check: GpuCheck }>("POST", "/acceleration/check", body),
    cancelGpuCheck: () => request<null>("DELETE", "/acceleration/check"),

    // 3.23：标注。存的时候带读到的版本，别人改过时 412 revision_mismatch。传上来的标注要先检查通过，
    // 否则 409 dataset_not_ready。
    datasetImages: (name: string) => request<DatasetImages>("GET", datasetUrl(name, "images")),
    labels: (name: string, path: string) =>
        request<ImageLabels>("GET", datasetUrl(name, "labels", path)),
    putLabels: (
        name: string,
        path: string,
        body: { width: number; height: number; objects: readonly LabelObject[] },
        revision: string,
    ) =>
        request<{ revision: string }>("PUT", datasetUrl(name, "labels", path), body, {
            "If-Match": `"${revision}"`,
        }),
    // 改回没标。
    deleteLabels: (name: string, path: string) =>
        request<null>("DELETE", datasetUrl(name, "labels", path)),
    // 整份换掉：id 为 null 的是新加的，少了的删掉；还有目标在用时 409 class_in_use。
    putClasses: (
        name: string,
        classes: readonly { id: number | null; name: string }[],
        deleteObjects: boolean,
        revision: string,
    ) =>
        request<{ revision: string; classes: LabelClass[] }>(
            "PUT",
            datasetUrl(name, "classes"),
            { classes, delete_objects: deleteObjects },
            { "If-Match": `"${revision}"` },
        ),
    // 3.24：标注助手。算一次可能要几十秒（没有显卡、换了一张图）。
    assistant: () => request<{ assistant: AssistantStatus }>("GET", "/training/assistant"),
    startAssistant: (model: string) =>
        request<{ assistant: AssistantStatus }>("POST", "/training/assistant", { model }),
    stopAssistant: () => request<null>("DELETE", "/training/assistant"),
    // 先算好，后面点就快了；又来了新的时 409 superseded。
    prepareImage: (view: AssistantView) =>
        request<null>("POST", "/training/assistant/prepare", view),
    segment: (
        body: AssistantView & {
            points: readonly (readonly [number, number, 0 | 1])[];
            box: LabelObject["box"] | null;
        },
    ) => request<{ object: Outline | null }>("POST", "/training/assistant/segment", body),
    // 找出同一张图里和框住的一样的，按分数从高到低。
    findAlike: (
        body: AssistantView & { boxes: readonly LabelObject["box"][]; threshold: number },
    ) => request<{ objects: Outline[] }>("POST", "/training/assistant/find", body),
    weights: () => request<{ weights: WeightsInfo[] }>("GET", "/training/weights"),
    deleteWeights: (id: string) =>
        request<null>("DELETE", `/training/weights/${encodeURIComponent(id)}`),
    trainingJobs: (limit: number) =>
        request<{ jobs: TrainingJob[]; more: boolean }>("GET", `/training/jobs?limit=${limit}`),
    // 训练任务另带每轮的结果 history。
    trainingJob: (id: number) => request<{ job: TrainingJob }>("GET", `/training/jobs/${id}`),
    startTrainingJob: (body: TrainingJobRequest) =>
        request<{ job: TrainingJob }>("POST", "/training/jobs", body),
    // 取消：等进程都退出了才返回。
    cancelTrainingJob: (id: number) => request<null>("DELETE", `/training/jobs/${id}`),
    // 提前结束训练，用目前最好的一轮出模型；还没跑完一轮、已经在导出时 409 cannot_stop。
    stopTrainingJob: (id: number) =>
        request<{ job: TrainingJob }>("POST", `/training/jobs/${id}/stop`),
    trainingJobLog: (id: number, tail: number) =>
        request<{ lines: string[]; truncated: boolean }>(
            "GET",
            `/training/jobs/${id}/log?tail=${tail}`,
        ),

    records: (params: URLSearchParams) =>
        request<{ records: RecordSummary[]; more: boolean }>("GET", "/records?" + params),
    record: (id: number) => request<{ record: RecordDetail }>("GET", "/records/" + id),
    recordRegion: (id: number, x: number, y: number, w: number, h: number, input?: string) =>
        requestImage(`/records/${id}/region?x=${x}&y=${y}&w=${w}&h=${h}${inputQuery(input)}`),
    recordImage: (id: number, side: number, input?: string) =>
        requestImage(`/records/${id}/image?max_side=${side}${inputQuery(input)}`),

    // 3.6：开始、停止都等服务做完才返回（带模型的流程开始要几秒到几十秒），返回运行状态。要 engineer。
    startRun: () => request<RunState>("POST", "/run/start"),
    stopRun: () => request<RunState>("POST", "/run/stop"),

    // 只换令牌，不立即写入 sessionStorage：用于登录失效后先确认是不是同一个账号。
    authenticate: (user: string, password: string) =>
        request<LoginResult>("POST", "/auth/login", { user, password }),

    async login(user: string, password: string): Promise<LoginResult> {
        const result = await api.authenticate(user, password);
        setToken(result.token);
        return result;
    },

    // 作废指定令牌（例如换账号登录后取消丢掉草稿），不影响当前页面的登录状态。
    async revokeToken(t: string): Promise<void> {
        await request<null>("POST", "/auth/logout", undefined, {
            Authorization: `Bearer ${t}`,
        }).catch(() => undefined);
    },

    // 改自己的密码，这次登录接着能用。
    changePassword: (oldPassword: string, newPassword: string) =>
        request<null>("PUT", "/auth/password", {
            old_password: oldPassword,
            new_password: newPassword,
        }),

    // 3.26：管理员管账号，不能是自己的。
    users: () => request<{ users: UserInfo[] }>("GET", "/users"),
    addUser: (name: string, role: Role, password: string) =>
        request<{ user: UserInfo }>("POST", "/users", { name, role, password }),
    setUserRole: (name: string, role: Role) =>
        request<{ user: UserInfo }>("PUT", userPath(name), { role }),
    setUserPassword: (name: string, password: string) =>
        request<{ user: UserInfo }>("PUT", userPath(name), { password }),
    deleteUser: (name: string) => request<null>("DELETE", userPath(name)),

    // 服务那边作废令牌、解开它持有的锁。连不上服务也在本地清掉。
    async logout(): Promise<void> {
        try {
            await request<null>("POST", "/auth/logout");
        } finally {
            setToken(null);
        }
    },
};

function inputQuery(input?: string) {
    return input === undefined ? "" : "&input=" + encodeURIComponent(input);
}
