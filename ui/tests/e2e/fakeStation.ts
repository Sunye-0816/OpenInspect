// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 假的检测服务：给出 ui/dist 和界面用到的几个 HTTP 接口，WebSocket 上发什么由测试决定。用来测真服务
// 做不出来的画面：各种几何输出的叠加、指定的判定和计数（截图）、大量预览图（性能）、各种流程图
// （注册表和流程文件由测试给）、流程的锁（别人锁着、锁过期、被管理员解开）、保存流程（加载出错等由测试给）、
// 留着的帧、样图和试跑（图和结果由测试给）。
// 界面的 WebSocket 开在 Web Worker 里，Playwright 的 routeWebSocket 拦不到，所以自己当服务端。
// WebSocket（RFC 6455）只实现到够用：发出的帧不分片、不加掩码；收到的帧带掩码，只认文本、关闭和 ping。

import { createHash } from "node:crypto";
import { readFile } from "node:fs/promises";
import { createServer, type IncomingMessage, type Server, type ServerResponse } from "node:http";
import type { AddressInfo, Socket } from "node:net";
import path from "node:path";
import type {
    Acceleration,
    CameraDriverDevices,
    FlowFileInfo,
    FlowParamChange,
    FlowParamsApplied,
    FontContent,
    FontGlyph,
    CertificateInfo,
    FontInfo,
    FrameInfo,
    GpuCheck,
    HttpsState,
    IntegrationState,
    LockInfo,
    MesCertificate,
    ModelInfo,
    OpcUaClient,
    Registry,
    Role,
    RunError,
    RunState,
    RunStateName,
    SampleInfo,
    StationRun,
    StationStats,
    TryNodeResult,
    TryRequest,
    TryResult,
} from "../../src/api/types";
import type { CycleMessage, OutputValue } from "../../src/live/messages";
import type { ImageHeader } from "../../src/live/oiim";
import { FakeTune } from "./fakeTune";
import { previewSize } from "./parts";

const UI_DIST = path.resolve(import.meta.dirname, "..", "..", "dist");
const WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
const TIME = "2026-12-11T09:00:00.000+08:00";

const CONTENT_TYPES: Record<string, string> = {
    ".html": "text/html; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".css": "text/css; charset=utf-8",
};

// 打开着、没出错的 OPC UA 服务器，按需改几项。
export function opcuaState(
    fields: Partial<NonNullable<IntegrationState["opcua"]>> = {},
): NonNullable<IntegrationState["opcua"]> {
    return {
        endpoint: "opc.tcp://0.0.0.0:4840",
        sessions: 0,
        error: null,
        security: "none",
        rejected_clients: 0,
        ...fields,
    };
}

// 一张自签名证书的内容。pem 只是样子像，界面不解析它。
export function certificate(name: string, fields: Partial<CertificateInfo> = {}): CertificateInfo {
    const sha256 = createHash("sha256").update(name).digest("hex");
    return {
        subject: `CN=${name}`,
        issuer: `CN=${name}`,
        self_signed: true,
        names: [],
        not_before: "2026-12-24T10:00:00.000+08:00",
        not_after: "2036-12-22T10:00:00.000+08:00",
        sha256,
        pem: `-----BEGIN CERTIFICATE-----\n${btoa(sha256)}\n-----END CERTIFICATE-----\n`,
        ...fields,
    };
}

// 全是 0 的统计，按需改几项。
export function stats(fields: Partial<StationStats> = {}): StationStats {
    const timing = { mean: 0, p50: 0, p95: 0, max: 0 };
    return {
        elapsed_sec: 0,
        cycles: 0,
        pass_count: 0,
        fail_count: 0,
        none_count: 0,
        error_count: 0,
        dropped_frames: 0,
        reconnect_count: 0,
        camera_error_count: 0,
        missed_triggers: 0,
        timing_count: 0,
        flow_ms: timing,
        latency_ms: timing,
        rate_per_sec: 0,
        saved_images: 0,
        save_dropped: 0,
        ...fields,
    };
}

export function cycle(
    station: string,
    seq: number,
    outcome: CycleMessage["outcome"],
    outputs: Record<string, OutputValue> = {},
    errorMessage = "",
    partId: string | null = null,
): CycleMessage {
    return {
        type: "cycle",
        time: TIME,
        station,
        seq,
        frame_id: seq,
        part_id: partId,
        trigger_id: null,
        outcome,
        error: outcome === "error" ? { code: "Internal", message: errorMessage } : null,
        flow_ms: 35.2,
        latency_ms: 48.1,
        outputs,
    };
}

// 二进制图像（接口文档第 5 节）：头 JSON 用空格补齐到 8 的倍数，再接紧排的像素。
export function encodeImage(
    header: Omit<ImageHeader, "type" | "x" | "y" | "depth" | "frame_id">,
    pixels: Uint8Array,
): Buffer {
    return encodeOiim(
        { type: "preview", frame_id: header.seq, x: 0, y: 0, depth: "u8", ...header },
        pixels,
    );
}

function encodeOiim(header: Record<string, unknown>, pixels: Uint8Array): Buffer {
    let json = JSON.stringify(header);
    json += " ".repeat((8 - ((8 + Buffer.byteLength(json)) % 8)) % 8);
    const head = Buffer.from(json, "utf8");
    const out = Buffer.alloc(8 + head.length + pixels.byteLength);
    out.write("OIIM", 0, "latin1");
    out.writeUInt32LE(head.length, 4);
    head.copy(out, 8);
    out.set(pixels, 8 + head.length);
    return out;
}

// 服务这边的一个 WebSocket 连接。
export class FakeSocket {
    private readonly socket: Socket;
    private input = Buffer.alloc(0);
    private readonly messages: unknown[] = []; // 浏览器发来、还没人取的 JSON
    private readonly waiters: ((m: unknown) => void)[] = [];
    closed = false;

    constructor(socket: Socket) {
        this.socket = socket;
        socket.setNoDelay(true);
        socket.on("data", (chunk: Buffer) => this.onData(chunk));
        socket.on("close", () => {
            this.closed = true;
        });
        socket.on("error", () => undefined);
    }

    // 浏览器发来的下一条 JSON。
    next(): Promise<unknown> {
        if (this.messages.length > 0) return Promise.resolve(this.messages.shift());
        return new Promise((resolve) => this.waiters.push(resolve));
    }

    sendJson(message: unknown): void {
        this.send(1, Buffer.from(JSON.stringify(message), "utf8"));
    }

    sendBinary(data: Buffer): void {
        this.send(2, data);
    }

    close(code: number): void {
        const payload = Buffer.alloc(2);
        payload.writeUInt16BE(code);
        this.send(8, payload);
        this.closed = true;
        this.socket.end();
    }

    // 还没发出去的字节数：发得比浏览器收得快时测试可以先等一等。
    get pendingBytes(): number {
        return this.socket.writableLength;
    }

    private send(opcode: number, payload: Buffer): void {
        if (this.closed) return;
        const length = payload.length;
        let head: Buffer;
        if (length < 126) {
            head = Buffer.from([0x80 | opcode, length]);
        } else if (length < 65536) {
            head = Buffer.alloc(4);
            head[1] = 126;
            head.writeUInt16BE(length, 2);
        } else {
            head = Buffer.alloc(10);
            head[1] = 127;
            head.writeBigUInt64BE(BigInt(length), 2);
        }
        head[0] = 0x80 | opcode;
        this.socket.write(head);
        this.socket.write(payload);
    }

    private onData(chunk: Buffer): void {
        this.input = Buffer.concat([this.input, chunk]);
        for (;;) {
            if (this.input.length < 2) return;
            const opcode = (this.input[0] ?? 0) & 0x0f;
            const second = this.input[1] ?? 0;
            let length = second & 0x7f;
            let offset = 2;
            if (length === 126) {
                if (this.input.length < 4) return;
                length = this.input.readUInt16BE(2);
                offset = 4;
            } else if (length === 127) {
                if (this.input.length < 10) return;
                length = Number(this.input.readBigUInt64BE(2));
                offset = 10;
            }
            const maskLength = (second & 0x80) !== 0 ? 4 : 0;
            if (this.input.length < offset + maskLength + length) return;
            const mask = this.input.subarray(offset, offset + maskLength);
            const start = offset + maskLength;
            const payload = Buffer.from(this.input.subarray(start, start + length));
            for (let i = 0; maskLength > 0 && i < payload.length; i++) {
                payload[i] = (payload[i] ?? 0) ^ (mask[i % 4] ?? 0);
            }
            this.input = this.input.subarray(start + length);
            if (opcode === 1) {
                const message: unknown = JSON.parse(payload.toString("utf8"));
                const waiter = this.waiters.shift();
                if (waiter !== undefined) waiter(message);
                else this.messages.push(message);
            } else if (opcode === 8) {
                this.closed = true;
                this.socket.end();
                return;
            } else if (opcode === 9) {
                this.send(10, payload);
            }
        }
    }
}

export interface Hello {
    type: "hello";
    token: string | null;
    subscribe?: Record<string, unknown>;
}

// GET /api/v1/stations/<id>/flow 的回复。
export interface FlowReply {
    status: number;
    body: unknown;
}

// 留着的帧、样图的原图：取图时按 max_side 缩小（同服务的规则），像素由 render 按要的尺寸画（8 位，彩色为 BGR）。
export interface FakeImage {
    width: number;
    height: number;
    channels: 1 | 3;
    render(width: number, height: number): Uint8Array;
}

// 灰度渐变图，左暗右亮。
export function gradient(width: number, height: number): FakeImage {
    return {
        width,
        height,
        channels: 1,
        render(w, h) {
            const pixels = new Uint8Array(w * h);
            for (let y = 0; y < h; y++) {
                for (let x = 0; x < w; x++) pixels[y * w + x] = Math.round((x / w) * 200) + 30;
            }
            return pixels;
        },
    };
}

// 试跑请求带的流程里的节点 ID 和算子名。
function triedNodes(body: TryRequest): { id: string; op: string }[] {
    const content = body.content as { nodes?: unknown } | undefined;
    if (!Array.isArray(content?.nodes)) return [];
    return content.nodes.flatMap((n: unknown) => {
        const node = n as { id?: unknown; op?: unknown };
        return typeof node.id === "string" && typeof node.op === "string"
            ? [{ id: node.id, op: node.op }]
            : [];
    });
}

// 试跑的回复：每个节点都跑完，输出由 outputs 按节点 ID 给（没给的没有输出）。
export function tryResult(
    body: TryRequest,
    image: { width: number; height: number; channels: number },
    outputs: Record<string, Record<string, OutputValue>> = {},
): TryResult {
    const nodes = triedNodes(body).map(({ id, op }): TryNodeResult => ({
        id,
        op,
        state: "ok",
        elapsed_ms: 1.5,
        error: null,
        outputs: outputs[id] ?? {},
    }));
    return {
        image: { ...body.image, ...image, depth: "u8" },
        reused: false,
        load_ms: 12.5,
        total_ms: nodes.length * 1.5,
        error: null,
        nodes,
    };
}

async function readBytes(req: IncomingMessage): Promise<Buffer> {
    const chunks: Buffer[] = [];
    for await (const chunk of req) chunks.push(chunk as Buffer);
    return Buffer.concat(chunks);
}

export function flowPath(station: string): string {
    return `D:/OpenInspect/一号线/flows/${station}.json`;
}

// 流程文件在：200，路径按工位 ID 编。
export function flowFile(station: string, content: unknown, sharedWith: string[] = []): FlowReply {
    const file: FlowFileInfo = {
        station,
        path: flowPath(station),
        shared_with: sharedWith,
        revision: "0123456789abcdef",
        content,
        text: content === null ? "{" : null,
    };
    return { status: 200, body: file };
}

// 流程文件不在：404 file_not_found，error 之外带 path 和 shared_with。
export function missingFlowFile(station: string): FlowReply {
    const path = flowPath(station);
    return {
        status: 404,
        body: {
            error: {
                code: "NotFound",
                reason: "file_not_found",
                message: `flow file not found: ${path}`,
            },
            path,
            shared_with: [],
        },
    };
}

// 保存流程（PUT）收到的请求；ifMatch 去掉了引号。
export interface FlowSave {
    station: string;
    ifMatch: string | null;
    ifNoneMatch: string | null;
    content: unknown;
}

function errorBody(code: string, reason: string, message: string): unknown {
    return { error: { code, reason, message } };
}

async function readJson(req: IncomingMessage): Promise<unknown> {
    const chunks: Buffer[] = [];
    for await (const chunk of req) chunks.push(chunk as Buffer);
    try {
        return JSON.parse(Buffer.concat(chunks).toString("utf8"));
    } catch {
        return null;
    }
}

export class FakeStation {
    // GET /api/v1/run 和 welcome 给的运行状态，测试可以直接改。
    run: RunState;
    // GET /api/v1/registry 给的注册表。
    registry: Registry = { operators: [], backends: [], camera_drivers: [] };
    // 每个工位的流程；没有的按流程文件不在（404）。工位文件里的工位就是 run 里的工位。
    readonly flows = new Map<string, FlowReply>();
    // GET /api/v1/station-file 的 problem（工位文件有错）。
    stationFileProblem: RunError | null = null;
    // 工位文件里相机的 input（取到的图放进流程的哪个输入）；没有的不写，按默认 image。
    readonly cameraInputs = new Map<string, string>();
    // GET /api/v1/cameras 给的相机；查找了几次；cameraGate 不是 null 时先不回复。
    cameraDrivers: CameraDriverDevices[] = [
        { name: "acquire.aravis", available: true, error: null, cameras: [] },
    ];
    cameraSearches = 0;
    cameraGate: Promise<void> | null = null;
    // 工位文件里相机的其它键（features、trigger 等），按工位。
    readonly cameraExtras = new Map<string, Record<string, unknown>>();
    // 调曝光（3.31）。
    readonly tune = new FakeTune(gradient(640, 480));
    // 保存过的工位文件，没保存过时按 run 里的工位拼一个；收到的保存请求；工位文件的锁。
    stationFile: { revision: string; content: unknown } | null = null;
    readonly stationFileSaves: { ifMatch: string | null; content: unknown }[] = [];
    stationFileLock: { lock: LockInfo; token: string | null } | null = null;
    // 收到的拍照信号（工位），回复由测试放进来，用一个少一个；没有时收下。
    readonly triggers: string[] = [];
    readonly triggerReplies: FlowReply[] = [];
    // 流程的锁，按流程文件的路径。token 为 null 的是测试放的别人的锁。
    readonly flowLocks = new Map<string, { lock: LockInfo; token: string | null }>();
    // 收到的锁定、续期、解锁请求，例如 "POST top"、"DELETE top"，以及完整明细（含查询参数 id）。
    readonly lockRequests: string[] = [];
    readonly lockCalls: { method: string; station: string; id: string | null }[] = [];
    // 拖慢锁定请求（POST）的 HTTP 回复：发完 WebSocket lock 推送后先等这个 Promise，便于测试 acquiring 期间的界面。
    lockReplyGate: Promise<void> | null = null;
    private lockCount = 0;
    // 收到的保存流程的请求。
    readonly flowSaves: FlowSave[] = [];
    // 下一次保存流程的回复：真服务加载流程才查得出的错（节点出错、相机对不上等）由测试放进来，用一个少一个；
    // 没有时按真服务的顺序查运行中、锁、版本，通过就保存。
    readonly saveReplies: FlowReply[] = [];
    // 3.30 收到的运行中改参数请求；可按次注入回复。
    readonly flowParamSaves: { station: string; ifMatch: string | null; changes: unknown }[] = [];
    readonly paramReplies: FlowReply[] = [];
    readonly paramNextSeq = new Map<string, number>();
    private saveCount = 0;
    // 读流程（GET）和运行状态的次数。
    flowReads = 0;
    runReads = 0;
    // 3.8 每个工位留着的帧，从新到旧。
    readonly frames = new Map<string, { info: FrameInfo; image: FakeImage }[]>();
    // 3.18 模型库（只有读的接口）；reports 是训练报告，按模型的名字。
    models: ModelInfo[] = [];
    readonly reports = new Map<string, Record<string, unknown>>();
    // 3.28 字模库。content 为 null 的是用不了的文件。存、删以后推 fonts_changed。
    readonly fonts = new Map<string, { info: FontInfo; content: FontContent | null }>();
    // 收到的存字模的请求。
    readonly fontSaves: { name: string; ifMatch?: string; ifNoneMatch?: string }[] = [];
    // 3.12 样图，从新到旧。上传的文件不解码：图用 uploadImage 画。
    readonly samples: { info: SampleInfo; image: FakeImage }[] = [];
    uploadImage: FakeImage = gradient(640, 480);
    // 收到的上传：名字和字节数。下一次上传的回复（坏图等）由测试放进来，用一个少一个。
    readonly uploads: { name: string; bytes: number }[] = [];
    readonly uploadReplies: FlowReply[] = [];
    private sampleCount = 0;
    // 收到的试跑请求。回复由 tryReply 给（测试可以换），没换时每个节点都跑完、没有输出；
    // tryDelayMs 让试跑多等一会儿（测“正在试跑”）。
    readonly tryRequests: { station: string; body: TryRequest }[] = [];
    tryReply: (station: string, body: TryRequest) => FlowReply = (_station, body) => ({
        status: 200,
        body: tryResult(body, { width: 640, height: 480, channels: 1 }),
    });
    tryDelayMs = 0;
    // 同时在跑的试跑请求最多有几个（界面同一时间只发一个）。
    tryMostAtOnce = 0;
    private tryInFlight = 0;
    // 取过的图：例如 "frame top 3 160"、"sample 2 1024"（最后是 max_side）。
    recordImage: FakeImage | null = null;
    recordInputs: string[] = [];
    recordOutputs: Record<string, OutputValue> = {
        "locate.pose": { type: "Pose2D", value: { x_px: 200, y_px: 100 } },
    };
    recordMissing = false;
    recordPartId: string | null = null;
    // 3.16 对接状态，默认都没打开。
    integration: IntegrationState = { config_error: null, opcua: null, mes: null, plc: null };
    integrationReads = 0;
    // 3.29 网页加密。PUT 存进来的在 httpsSaves，换证书的在 httpsCertificates；httpsReplies 是接下来几次要回的错。
    https: HttpsState = {
        supported: true,
        enabled: false,
        port: 8643,
        http: "allow",
        listen: "0.0.0.0",
        running: false,
        error: null,
        certificate: null,
        suggested_names: ["AOI-01", "192.168.1.20"],
    };
    httpsPortBusy = false; // 打开以后端口起不来
    readonly httpsSaves: unknown[] = [];
    readonly httpsCertificates: unknown[] = [];
    readonly httpsReplies: FlowReply[] = [];
    // 3.16 MES 的证书，连不上时为 null；OPC UA 的客户端。
    mesCertificate: MesCertificate | null = null;
    opcuaClients: { trusted: OpcUaClient[]; rejected: OpcUaClient[] } = {
        trusted: [],
        rejected: [],
    };
    opcuaCertificate = certificate("AOI-01 OPC UA", { names: ["AOI-01", "192.168.1.20"] });
    // 3.16 对接设置：content 是文件里的原文（带口令），给出去时换成 null。没有文件时 revision 为 null。
    integrationConfig: { revision: string | null; content: Record<string, unknown> | null } = {
        revision: null,
        content: null,
    };
    integrationProblem: RunError | null = null;
    // 收到的 PUT 和测试消息；下一次 PUT 的回复由测试放进来，用一个少一个。
    readonly integrationSaves: { content: unknown; ifMatch?: string; ifNoneMatch?: string }[] = [];
    readonly integrationReplies: FlowReply[] = [];
    readonly mesTests: unknown[] = [];
    mesTestReply: FlowReply = {
        status: 200,
        body: { outcome: "accepted", elapsed_ms: 38, message: null },
    };
    readonly imageReads: string[] = [];
    // 3.25 显卡加速，默认是没装这个组件的电脑。改了以后用 pushAcceleration、pushGpuCheck 推给页面。
    acceleration: Acceleration = {
        state: "unavailable",
        error: null,
        gpu: null,
        runtime: null,
        package: null,
        check_needed: true,
        cache_bytes: 0,
    };
    gpuCheck: GpuCheck | null = null;
    // 收到的开关、装、删、检查的请求，例如 {method: "PUT", path: "", body: {enabled: true}}。回复由
    // accelerationReply 给，没给时照原样返回现在的状态。
    readonly accelerationRequests: { method: string; path: string; body: unknown }[] = [];
    accelerationReply: (method: string, path: string, body: unknown) => FlowReply | null = () =>
        null;
    // 3.17 传的大文件：名字和字节数，编号是 up-1、up-2……
    readonly fileUploads: { name: string; bytes: number }[] = [];
    // 认得的令牌（页面放在 sessionStorage 里的），别的令牌按服务重启过处理（401）。
    readonly tokens = new Map<string, { user: string; role: Role }>();
    // 可以用 POST /api/v1/auth/login 登录的账号。
    readonly users = new Map<string, { password: string; role: Role }>();
    // 模拟从别的电脑打开：没带有效令牌时 /info 报 login_required，其它接口返 401。
    loginRequired = false;
    private issuedTokens = 0;
    private readonly server: Server;
    private readonly sockets: FakeSocket[] = [];
    private readonly waiters: ((s: FakeSocket) => void)[] = [];

    private constructor(server: Server, stations: string[]) {
        this.server = server;
        this.run = {
            state: "running",
            started_at: TIME,
            started_by: "eng",
            last_error: null,
            stations: stations.map((id): StationRun => ({
                id,
                state: "running",
                camera_message: "",
                trigger: "camera",
                trigger_ready: null,
                total: stats(),
                backends: [],
            })),
        };
    }

    static async start(stations: string[]): Promise<FakeStation> {
        const server = createServer();
        const station = new FakeStation(server, stations);
        server.on("request", (req, res) => void station.onRequest(req, res));
        server.on("upgrade", (req: IncomingMessage, socket: Socket) =>
            station.onUpgrade(req, socket),
        );
        await new Promise<void>((resolve) => server.listen(0, "127.0.0.1", resolve));
        return station;
    }

    url(): string {
        return `http://127.0.0.1:${(this.server.address() as AddressInfo).port}/`;
    }

    // 等页面连上来、发来 hello，回 welcome。令牌不认识时不回，由测试决定怎么关。
    async accept(): Promise<{ socket: FakeSocket; hello: Hello }> {
        const socket = await this.nextSocket();
        const hello = (await socket.next()) as Hello;
        const who = this.who(hello.token);
        if (who !== null) {
            socket.sendJson({
                type: "welcome",
                api_version: 1,
                user: who.user,
                role: who.role,
                server_time: TIME,
                run: this.run,
                locks: [...this.flowLocks.values()].map((l) => l.lock),
            });
        }
        return { socket, hello };
    }

    // 别人锁上了一个工位的流程（推 lock 消息）。
    lockFlowAsOther(station: string, user: string, client = "192.168.1.60"): LockInfo {
        const lock = this.newLock(station, user, client);
        this.flowLocks.set(lock.path, { lock, token: null });
        this.broadcastLock(station, lock);
        return lock;
    }

    // 锁过期了或者被管理员解开了（推 lock 消息）。
    releaseFlowLock(station: string): void {
        this.flowLocks.delete(this.pathOf(station));
        this.broadcastLock(station, null);
    }

    setMulti(inputs = ["top", "side"]) {
        const s = this.run.stations[0]!;
        s.cameras = inputs.map((input) => ({ input, state: "running", message: "" }));
        s.pairing = { window_ms: 50, min_interval_ms: 450, max_offset_ms: 8 };
        return s;
    }

    // 别人开始、停止了运行：改 run，推 run_state（界面收到以后还会再读一次 GET /api/v1/run）。
    setRunState(state: RunStateName, by = "li"): void {
        const station = state === "running" ? "running" : "stopped";
        this.run = {
            ...this.run,
            state,
            stations: this.run.stations.map((s) => ({ ...s, state: station })),
        };
        for (const s of this.sockets) {
            s.sendJson({ type: "run_state", time: TIME, state, by, error: null });
        }
    }

    // 别人保存了流程：换成新内容和新版本，推 config_changed。返回新版本。
    changeFlowAsOther(station: string, content: unknown, by = "li"): string {
        const revision = this.nextRevision();
        const old = this.flows.get(station);
        const shared = old?.status === 200 ? (old.body as FlowFileInfo).shared_with : [];
        this.flows.set(station, this.savedFile(station, content, revision, shared));
        this.broadcastConfigChanged([station, ...shared], revision, by);
        return revision;
    }

    // 别人在运行中用 3.30 改了参数：文件和正在跑的一起换成新版本，推带 applied 的 config_changed。
    applyParamsAsOther(station: string, content: unknown, by = "li"): string {
        const revision = this.nextRevision();
        this.flows.set(station, this.savedFile(station, content, revision, []));
        this.run.stations = this.run.stations.map((s) =>
            s.id === station ? { ...s, flow_revision: revision } : s,
        );
        this.broadcastConfigChanged([station], revision, by, [{ station, from_seq: 500 }]);
        return revision;
    }

    // 别人改了工位文件（例如改了共用名单或把工位改绑到别的流程文件）：推 config_changed (station_file)。
    // 不给内容时只是版本变了。返回新版本。
    changeStationFile(by = "li", content = this.stationFileNow().content): string {
        const revision = this.nextRevision();
        this.stationFile = { revision, content };
        for (const s of this.sockets) {
            s.sendJson({
                type: "config_changed",
                time: TIME,
                what: "station_file",
                stations: [],
                revision,
                by,
            });
        }
        return revision;
    }

    private pathOf(station: string): string {
        const reply = this.flows.get(station);
        const body = reply?.body as { path?: unknown } | undefined;
        return typeof body?.path === "string" ? body.path : flowPath(station);
    }

    private nextRevision(): string {
        return (++this.saveCount).toString(16).padStart(16, "0");
    }

    private savedFile(station: string, content: unknown, revision: string, shared: string[]) {
        const file: FlowFileInfo = {
            station,
            path: this.pathOf(station),
            shared_with: shared,
            revision,
            content,
            text: null,
        };
        return { status: 200, body: file };
    }

    private broadcastConfigChanged(
        stations: string[],
        revision: string,
        by: string | null,
        applied: FlowParamsApplied[] = [],
    ): void {
        for (const s of this.sockets) {
            s.sendJson({
                type: "config_changed",
                time: TIME,
                what: "flow",
                stations,
                revision,
                applied,
                by,
            });
        }
    }

    // 字模库里放一个文件（以 by 的名义存），推 fonts_changed。glyphs 为 null 是用不了的文件。
    putFont(name: string, glyphs: FontGlyph[] | null, by = "li"): FontInfo {
        const info: FontInfo = {
            name,
            path: `D:/OpenInspect/一号线/fonts/${name}.json`,
            revision: this.nextRevision(),
            glyphs: glyphs?.length ?? 0,
            chars: [...new Set(glyphs?.map((g) => g.char))].sort(),
            problem:
                glyphs === null
                    ? { code: "InvalidArgument", message: "font file is not valid JSON" }
                    : null,
            size_bytes: 1000,
            time: TIME,
            used_by: this.fonts.get(name)?.info.used_by ?? [],
        };
        const content: FontContent | null =
            glyphs === null ? null : { format: "openinspect.ocr_font", version: 1, name, glyphs };
        this.fonts.set(name, { info, content });
        this.broadcastFonts(name, "saved", by);
        return info;
    }

    private broadcastFonts(font: string, change: "saved" | "deleted", by: string | null): void {
        for (const s of this.sockets) {
            s.sendJson({ type: "fonts_changed", time: TIME, font, change, by });
        }
    }

    private async onFont(
        req: IncomingMessage,
        name: string,
        who: { user: string | null; role: Role },
        json: (status: number, body: unknown) => void,
        res: ServerResponse,
    ): Promise<void> {
        const old = this.fonts.get(name);
        if (req.method !== "GET" && who.role === "viewer") {
            json(403, errorBody("PermissionDenied", "", "engineer required"));
        } else if (req.method === "GET") {
            if (old === undefined) json(404, errorBody("NotFound", "font_not_found", "no font"));
            else json(200, { font: old.info, content: old.content });
        } else if (req.method === "DELETE") {
            const used = old?.info.used_by ?? [];
            if (used.length > 0) {
                const body = errorBody("FailedPrecondition", "font_in_use", "still used") as object;
                json(409, { ...body, used_by: used });
                return;
            }
            if (this.fonts.delete(name)) this.broadcastFonts(name, "deleted", who.user);
            res.writeHead(204).end();
        } else {
            const { content } = (await readJson(req)) as { content: FontContent };
            const ifMatch = req.headers["if-match"];
            const ifNoneMatch = req.headers["if-none-match"];
            this.fontSaves.push({ name, ifMatch, ifNoneMatch });
            if (ifNoneMatch === "*" && old !== undefined) {
                json(412, errorBody("FailedPrecondition", "file_exists", "the font exists"));
            } else if (ifNoneMatch !== "*" && old === undefined) {
                json(404, errorBody("NotFound", "font_not_found", "no font"));
            } else if (ifNoneMatch !== "*" && ifMatch !== `"${old?.info.revision}"`) {
                json(412, errorBody("FailedPrecondition", "revision_mismatch", "font changed"));
            } else {
                const font = this.putFont(name, content.glyphs, who.user ?? "");
                json(200, { font, backup: null });
            }
        }
    }

    pushAcceleration(change: Partial<Acceleration>, by: string | null = null): void {
        this.acceleration = { ...this.acceleration, ...change };
        for (const s of this.sockets) {
            s.sendJson({
                type: "acceleration",
                time: TIME,
                acceleration: this.acceleration,
                by,
            });
        }
    }

    pushGpuCheck(check: GpuCheck): void {
        this.gpuCheck = check;
        for (const s of this.sockets) {
            s.sendJson({ type: "acceleration_check", time: TIME, check });
        }
    }

    private async onAcceleration(
        req: IncomingMessage,
        path: string,
        json: (status: number, body: unknown) => void,
    ): Promise<void> {
        const method = req.method ?? "";
        if (method !== "GET") {
            const body = method === "DELETE" ? null : await readJson(req);
            this.accelerationRequests.push({ method, path, body });
            const reply = this.accelerationReply(method, path, body);
            if (reply !== null) {
                json(reply.status, reply.body);
                return;
            }
        }
        json(200, path === "/check" ? { check: this.gpuCheck } : this.acceleration);
    }

    // 别人改了对接设置：换成新内容和新版本，推 config_changed。
    changeIntegration(content: Record<string, unknown>, by = "li"): string {
        const revision = `cfg-${++this.saveCount}`;
        this.integrationConfig = { revision, content };
        for (const s of this.sockets) {
            s.sendJson({
                type: "config_changed",
                time: TIME,
                what: "integration",
                stations: [],
                revision,
                by,
            });
        }
        return revision;
    }

    private webCertificate(source: "generated" | "imported", names: string[]) {
        const issued = certificate(`web-${this.httpsCertificates.length}`, { names });
        return { ...issued, source };
    }

    private async onHttps(
        req: IncomingMessage,
        pathname: string,
        role: Role,
        json: (status: number, body: unknown) => void,
    ): Promise<void> {
        if (req.method === "GET") {
            json(200, this.https);
            return;
        }
        if (role !== "admin") {
            json(403, errorBody("PermissionDenied", "", "this needs the admin role"));
            return;
        }
        const body = await readJson(req);
        const renews = pathname.endsWith("/certificate");
        (renews ? this.httpsCertificates : this.httpsSaves).push(body);
        const reply = this.httpsReplies.shift();
        if (reply !== undefined) {
            json(reply.status, reply.body);
            return;
        }
        const local = ["localhost", "127.0.0.1", "::1"];
        if (renews) {
            const { generate } = body as { generate?: { names: string[] } };
            this.https = {
                ...this.https,
                certificate:
                    generate === undefined
                        ? this.webCertificate("imported", ["aoi.factory.local"])
                        : this.webCertificate("generated", [...generate.names, ...local]),
            };
        } else {
            const settings = body as Pick<HttpsState, "enabled" | "port" | "http">;
            this.https = {
                ...this.https,
                ...settings,
                running: settings.enabled && !this.httpsPortBusy,
                error: settings.enabled && this.httpsPortBusy ? "port 8643 is in use" : null,
            };
            if (settings.enabled) {
                this.https.certificate ??= this.webCertificate("generated", [
                    ...this.https.suggested_names,
                    ...local,
                ]);
            }
        }
        json(200, this.https);
    }

    private async onOpcUa(
        req: IncomingMessage,
        what: string,
        json: (status: number, body: unknown) => void,
    ): Promise<void> {
        const { trusted, rejected } = this.opcuaClients;
        if (what === "certificate") {
            if (req.method === "POST") {
                const { names } = this.opcuaCertificate;
                this.opcuaCertificate = certificate("AOI-01 renewed", { names });
            }
            json(200, { ...this.opcuaCertificate, application_uri: "urn:AOI-01:OpenInspect" });
        } else if (req.method === "GET") {
            json(200, this.opcuaClients);
        } else if (req.method === "DELETE") {
            const kept = trusted.filter((c) => !what.endsWith(c.certificate.sha256));
            this.opcuaClients = { trusted: kept, rejected };
            json(204, null);
        } else {
            const body = (await readJson(req)) as { sha256?: string; certificate?: string };
            const client: OpcUaClient | undefined =
                body.certificate === undefined
                    ? rejected.find((c) => c.certificate.sha256 === body.sha256)
                    : {
                          certificate: certificate("imported", { pem: body.certificate }),
                          application_uri: "urn:imported",
                          time: TIME,
                      };
            if (client === undefined) {
                json(404, errorBody("NotFound", "client_not_found", "no such client"));
                return;
            }
            this.opcuaClients = {
                trusted: [...trusted, { ...client, time: TIME }],
                rejected: rejected.filter((c) => c !== client),
            };
            json(200, client);
        }
    }

    private async onIntegration(
        req: IncomingMessage,
        pathname: string,
        who: { user: string | null; role: Role },
        json: (status: number, body: unknown) => void,
    ): Promise<void> {
        if (who.role !== "admin") {
            json(403, errorBody("PermissionDenied", "", "this needs the admin role"));
            return;
        }
        const opcua = /\/integration\/opcua\/(.*)$/.exec(pathname)?.[1];
        if (opcua !== undefined) {
            await this.onOpcUa(req, opcua, json);
            return;
        }
        if (pathname.endsWith("/mes/certificate")) {
            await readJson(req);
            if (this.mesCertificate !== null) json(200, this.mesCertificate);
            else json(503, errorBody("Unavailable", "mes_unreachable", "connection refused"));
            return;
        }
        const { revision, content } = this.integrationConfig;
        if (req.method === "GET") {
            const shown = structuredClone(content) as { mes?: { headers?: object } } | null;
            if (shown?.mes?.headers !== undefined) {
                shown.mes.headers = Object.fromEntries(
                    Object.keys(shown.mes.headers).map((name) => [name, null]),
                );
            }
            json(200, {
                path: "C:/ProgramData/OpenInspect/data/integration.json",
                revision,
                content: this.integrationProblem === null ? shown : null,
                problem: this.integrationProblem,
            });
            return;
        }
        const body = (await readJson(req)) as { content: Record<string, unknown> };
        if (pathname.endsWith("/test")) {
            this.mesTests.push(body.content);
            json(this.mesTestReply.status, this.mesTestReply.body);
            return;
        }
        const ifMatch = req.headers["if-match"];
        const ifNoneMatch = req.headers["if-none-match"];
        this.integrationSaves.push({ content: body.content, ifMatch, ifNoneMatch });
        const reply = this.integrationReplies.shift();
        if (reply !== undefined) {
            json(reply.status, reply.body);
            return;
        }
        if (revision === null ? ifNoneMatch !== "*" : ifMatch !== `"${revision}"`) {
            json(412, errorBody("FailedPrecondition", "revision_mismatch", "changed since"));
            return;
        }
        this.integrationProblem = null;
        // 真服务也是先推 config_changed，再回复。
        json(200, { revision: this.changeIntegration(body.content, who.user ?? ""), backup: null });
    }

    // 3.5 保存（替换、新建）流程：按真服务的顺序查运行中、锁、版本，不加载流程。保存好了换掉 flows 里的内容，
    // 推 config_changed。
    private async onFlowPut(
        req: IncomingMessage,
        station: string,
        token: string | null,
        who: { user: string | null; role: Role },
        json: (status: number, body: unknown) => void,
    ): Promise<void> {
        const body = await readJson(req);
        const header = (name: string) => {
            const v = req.headers[name];
            return typeof v === "string" ? v : null;
        };
        const ifMatch = header("if-match");
        const ifNoneMatch = header("if-none-match");
        this.flowSaves.push({
            station,
            ifMatch: ifMatch === null ? null : ifMatch.replace(/^"|"$/g, ""),
            ifNoneMatch,
            content:
                typeof body === "object" && body !== null
                    ? (body as { content?: unknown }).content
                    : undefined,
        });
        if (who.role === "viewer" || who.user === null) {
            json(403, errorBody("PermissionDenied", "", "engineer required"));
            return;
        }
        const injected = this.saveReplies.shift();
        if (injected !== undefined) {
            json(injected.status, injected.body);
            return;
        }
        if (this.run.state !== "stopped") {
            json(409, errorBody("FailedPrecondition", "running", "stop the run first"));
            return;
        }
        const held = this.flowLocks.get(this.pathOf(station));
        if (held === undefined) {
            json(409, errorBody("FailedPrecondition", "lock_required", "lock the flow first"));
            return;
        }
        if (held.token !== token) {
            json(409, {
                ...(errorBody("FailedPrecondition", "locked", "locked by someone else") as object),
                lock: held.lock,
            });
            return;
        }
        const old = this.flows.get(station);
        const file = old?.status === 200 ? (old.body as FlowFileInfo) : null;
        const saved = this.flowSaves.at(-1) as FlowSave;
        if (ifNoneMatch === "*") {
            if (file !== null) {
                json(412, errorBody("FailedPrecondition", "file_exists", "the file exists"));
                return;
            }
        } else if (saved.ifMatch === null) {
            json(428, errorBody("FailedPrecondition", "revision_required", "send If-Match"));
            return;
        } else if (file === null) {
            json(404, errorBody("NotFound", "file_not_found", "flow file not found"));
            return;
        } else if (saved.ifMatch !== file.revision) {
            json(412, errorBody("FailedPrecondition", "revision_mismatch", "the file changed"));
            return;
        }
        const revision = this.nextRevision();
        const shared = file?.shared_with ?? [];
        this.flows.set(station, this.savedFile(station, saved.content, revision, shared));
        this.broadcastConfigChanged([station, ...shared], revision, who.user);
        const n = String(this.saveCount).padStart(3, "0");
        json(200, {
            revision,
            backup: file === null ? null : `backups/20261211_093000_${n}_flow_${station}.json`,
            shared_with: shared,
        });
    }

    // 3.30 运行中改参数：按接口文档顺序检查 stopping、锁、版本、changes、needs_stop、flow_file_changed。
    private async onFlowParamsPut(
        req: IncomingMessage,
        station: string,
        token: string | null,
        who: { user: string | null; role: Role },
        json: (status: number, body: unknown) => void,
    ): Promise<void> {
        const body = (await readJson(req)) as { changes?: unknown } | null;
        const rawIfMatch = req.headers["if-match"];
        const ifMatch = typeof rawIfMatch === "string" ? rawIfMatch.replace(/^"|"$/g, "") : null;
        this.flowParamSaves.push({ station, ifMatch, changes: body?.changes });
        if (who.role === "viewer" || who.user === null) {
            json(403, errorBody("PermissionDenied", "", "engineer required"));
            return;
        }
        const injected = this.paramReplies.shift();
        if (injected !== undefined) {
            json(injected.status, injected.body);
            return;
        }
        if (this.run.state === "stopping") {
            json(409, errorBody("FailedPrecondition", "stopping", "the run is stopping"));
            return;
        }
        const held = this.flowLocks.get(this.pathOf(station));
        if (held === undefined) {
            json(409, errorBody("FailedPrecondition", "lock_required", "lock the flow first"));
            return;
        }
        if (held.token !== token) {
            json(409, {
                ...(errorBody("FailedPrecondition", "locked", "locked by someone else") as object),
                lock: held.lock,
            });
            return;
        }
        if (ifMatch === null) {
            json(428, errorBody("FailedPrecondition", "revision_required", "send If-Match"));
            return;
        }
        const old = this.flows.get(station);
        const file = old?.status === 200 ? (old.body as FlowFileInfo) : null;
        if (file === null) {
            json(404, errorBody("NotFound", "file_not_found", "flow file not found"));
            return;
        }
        if (ifMatch !== file.revision) {
            json(412, errorBody("FailedPrecondition", "revision_mismatch", "the file changed"));
            return;
        }
        const rawChanges = body?.changes;
        if (!Array.isArray(rawChanges) || rawChanges.length === 0 || rawChanges.length > 200) {
            json(400, errorBody("InvalidArgument", "", "changes must have 1 to 200 items"));
            return;
        }
        const content = structuredClone(file.content) as {
            nodes?: { id: string; op: string; params?: Record<string, unknown> }[];
        };
        const nodes = Array.isArray(content?.nodes) ? content.nodes : [];
        const seen = new Set<string>();
        const effective: {
            node: { id: string; op: string; params?: Record<string, unknown> };
            change: FlowParamChange;
            needsStop: boolean;
        }[] = [];
        for (const item of rawChanges) {
            if (
                typeof item !== "object" ||
                item === null ||
                typeof (item as { node?: unknown }).node !== "string" ||
                typeof (item as { param?: unknown }).param !== "string" ||
                !("value" in item)
            ) {
                json(400, errorBody("InvalidArgument", "", "bad change item"));
                return;
            }
            const c = item as FlowParamChange;
            const key = `${c.node}\0${c.param}`;
            if (seen.has(key)) {
                json(400, {
                    error: {
                        code: "InvalidArgument",
                        reason: "",
                        message: `duplicate change ${c.node}.${c.param}`,
                        node: c.node,
                        param: c.param,
                    },
                });
                return;
            }
            seen.add(key);
            const node = nodes.find((n) => n.id === c.node);
            if (node === undefined) {
                json(400, {
                    error: {
                        code: "InvalidArgument",
                        reason: "",
                        message: `node '${c.node}' is not in the flow`,
                        node: c.node,
                    },
                });
                return;
            }
            const op = this.registry.operators.find((o) => o.name === node.op);
            const def = op?.params.find((p) => p.name === c.param);
            if (op !== undefined && def === undefined) {
                json(400, {
                    error: {
                        code: "InvalidArgument",
                        reason: "",
                        message: `unknown parameter '${c.param}'`,
                        node: c.node,
                        param: c.param,
                    },
                });
                return;
            }
            const params = node.params ?? {};
            const hasOld = Object.hasOwn(params, c.param);
            const unchanged =
                (!hasOld && c.value === null) || (hasOld && Object.is(params[c.param], c.value));
            if (unchanged) continue;
            effective.push({
                node,
                change: c,
                needsStop: (def?.needs_stop ?? false) || (op?.side_effects ?? false),
            });
        }
        const shared = file.shared_with;
        if (effective.length === 0) {
            json(200, { revision: file.revision, backup: null, shared_with: shared, applied: [] });
            return;
        }
        const running = this.run.state === "running";
        if (running) {
            const blocked = effective.find((e) => e.needsStop);
            if (blocked !== undefined) {
                json(409, {
                    error: {
                        code: "FailedPrecondition",
                        reason: "needs_stop",
                        message: `parameter '${blocked.change.param}' of node '${blocked.change.node}' can only be changed while stopped`,
                        node: blocked.change.node,
                        param: blocked.change.param,
                    },
                });
                return;
            }
            const group = [station, ...shared];
            const mismatched = this.run.stations.some(
                (s) =>
                    group.includes(s.id) &&
                    s.flow_revision !== undefined &&
                    s.flow_revision !== null &&
                    s.flow_revision !== file.revision,
            );
            if (mismatched) {
                json(
                    409,
                    errorBody(
                        "FailedPrecondition",
                        "flow_file_changed",
                        "the flow file was changed after the run started",
                    ),
                );
                return;
            }
        }
        for (const e of effective) {
            if (e.node.params === undefined) e.node.params = {};
            if (e.change.value === null) delete e.node.params[e.change.param];
            else e.node.params[e.change.param] = e.change.value;
        }
        const revision = this.nextRevision();
        const affected = [station, ...shared];
        for (const stId of affected) {
            const others = affected.filter((x) => x !== stId);
            this.flows.set(stId, {
                status: 200,
                body: {
                    station: stId,
                    path: file.path,
                    shared_with: others,
                    revision,
                    content: structuredClone(content),
                    text: null,
                } satisfies FlowFileInfo,
            });
        }
        const applied: FlowParamsApplied[] = [];
        if (running) {
            this.run = {
                ...this.run,
                stations: this.run.stations.map((s) => {
                    if (!affected.includes(s.id)) return s;
                    const seq =
                        this.paramNextSeq.get(s.id) ??
                        (s.total.cycles > 0 ? s.total.cycles + 1 : 1);
                    this.paramNextSeq.set(s.id, seq + 1);
                    applied.push({ station: s.id, from_seq: seq });
                    return { ...s, flow_revision: revision };
                }),
            };
        }
        this.broadcastConfigChanged(affected, revision, who.user, applied);
        const n = String(this.saveCount).padStart(3, "0");
        json(200, {
            revision,
            backup: `backups/20261211_093000_${n}_flow_${station}.json`,
            shared_with: shared,
            applied,
        });
    }

    stationFileContent(): unknown {
        return this.stationFileNow().content;
    }

    private stationFileNow(): { revision: string; content: unknown } {
        if (this.stationFile !== null) return this.stationFile;
        return {
            revision: "fedcba9876543210",
            content: {
                format: "openinspect.station",
                version: 1,
                name: "一号线",
                stations: this.run.stations.map((s) => ({
                    id: s.id,
                    flow: `flows/${s.id}.json`,
                    cameras: [
                        {
                            ...(this.cameraInputs.has(s.id)
                                ? { input: this.cameraInputs.get(s.id) }
                                : {}),
                            driver: "acquire.aravis",
                            id: s.id,
                            ...this.cameraExtras.get(s.id),
                        },
                    ],
                })),
            },
        };
    }

    // 别人锁上了工位文件。
    lockStationFileAsOther(user: string): void {
        this.stationFileLock = { lock: this.newStationFileLock(user), token: null };
    }

    private newStationFileLock(user: string): LockInfo {
        const path = "D:/OpenInspect/一号线/station.json";
        return {
            ...this.newLock("", user, "127.0.0.1"),
            target: "station_file",
            path,
            stations: [],
        };
    }

    // 3.4、3.7 工位文件的读、锁、存，按真服务的顺序查运行中、锁、版本，不检查内容。
    private async onStationFile(
        req: IncomingMessage,
        url: URL,
        token: string | null,
        who: { user: string | null; role: Role },
        json: (status: number, body: unknown) => void,
        res: ServerResponse,
    ): Promise<void> {
        const now = this.stationFileNow();
        if (req.method === "GET") {
            json(200, {
                path: "D:/OpenInspect/一号线/station.json",
                ...now,
                text: null,
                problem: this.stationFileProblem,
            });
            return;
        }
        if (who.role === "viewer" || who.user === null) {
            json(403, errorBody("PermissionDenied", "", "engineer required"));
            return;
        }
        const held = this.stationFileLock;
        const locked = () =>
            json(409, {
                ...(errorBody("FailedPrecondition", "locked", "locked by someone else") as object),
                lock: held?.lock,
            });
        if (url.pathname.endsWith("/lock")) {
            if (req.method === "POST") {
                if (held !== null && held.token !== token) {
                    locked();
                    return;
                }
                const lock = this.newStationFileLock(who.user);
                this.stationFileLock = { lock, token };
                json(200, { lock });
                return;
            }
            if (held?.lock.id === url.searchParams.get("id")) this.stationFileLock = null;
            res.writeHead(204).end();
            return;
        }
        const body = (await readJson(req)) as { content?: unknown } | null;
        const header = req.headers["if-match"];
        const ifMatch = typeof header === "string" ? header.replace(/^"|"$/g, "") : null;
        this.stationFileSaves.push({ ifMatch, content: body?.content });
        if (this.run.state !== "stopped") {
            json(409, errorBody("FailedPrecondition", "running", "stop the run first"));
        } else if (held === null) {
            json(409, errorBody("FailedPrecondition", "lock_required", "lock the file first"));
        } else if (held.token !== token) {
            locked();
        } else if (ifMatch !== now.revision) {
            json(412, errorBody("FailedPrecondition", "revision_mismatch", "the file changed"));
        } else {
            const revision = this.changeStationFile(who.user, body?.content);
            json(200, { revision, backup: "backups/20261211_093000_001_station.json" });
        }
    }

    // 帧、样图、试跑（3.8、3.11、3.12）。是这几个路径时处理完返回 true。
    private async onTryRoutes(
        req: IncomingMessage,
        url: URL,
        who: { user: string | null; role: Role },
        json: (status: number, body: unknown) => void,
        res: ServerResponse,
    ): Promise<boolean> {
        const method = req.method ?? "";
        const engineer = who.role !== "viewer" && who.user !== null;
        const forbidden = () => json(403, errorBody("PermissionDenied", "", "engineer required"));
        const sendImage = (header: Record<string, unknown>, image: FakeImage) => {
            const maxSide = Number(url.searchParams.get("max_side") ?? "1024");
            const size = previewSize(image.width, image.height, maxSide);
            const pixels = image.render(size.width, size.height);
            res.writeHead(200, { "Content-Type": "application/octet-stream" });
            res.end(
                encodeOiim(
                    {
                        type: "image",
                        ...header,
                        x: 0,
                        y: 0,
                        width: size.width,
                        height: size.height,
                        channels: image.channels,
                        depth: "u8",
                        source_width: image.width,
                        source_height: image.height,
                    },
                    pixels,
                ),
            );
        };
        const tune = /^\/api\/v1\/stations\/([^/]+)\/camera\/tune(\/.*)?$/.exec(url.pathname);
        if (tune !== null) {
            if (!engineer) forbidden();
            else {
                const body = (await readJson(req)) as Record<string, unknown> | null;
                const station = decodeURIComponent(tune[1] ?? "");
                await this.tune.route(method, station, tune[2] ?? "", body, json, sendImage);
            }
            return true;
        }
        if (url.pathname.startsWith("/api/v1/records")) {
            const { type: _, outputs, ...summary } = cycle("top", 7, "fail", this.recordOutputs);
            const input = url.searchParams.get("input") ?? this.recordInputs[0];
            const row = {
                ...summary,
                ...(this.recordInputs.length
                    ? {
                          images: this.recordInputs.map((name) => ({
                              input: name,
                              frame_id: 7,
                              width: 800,
                              height: 600,
                              channels: 1,
                              depth: "u8",
                              offset_ms: 0,
                          })),
                      }
                    : {}),
                id: 42,
                part_id: this.recordPartId,
                time: new Date().toISOString(),
                image: { width: 800, height: 600, depth: "u8", channels: 1 },
            };
            if (url.pathname === "/api/v1/records") {
                const part = url.searchParams.get("part_id");
                const records = part === null || part === this.recordPartId ? [row] : [];
                json(200, { records, more: false });
            } else if (this.recordMissing)
                json(404, errorBody("NotFound", "record_not_found", "gone"));
            else if (url.pathname.endsWith("/42")) json(200, { record: { ...row, outputs } });
            else if (!this.recordImage) json(404, errorBody("NotFound", "image_gone", "gone"));
            else if (url.pathname.endsWith("/region")) {
                const read = (k: string) => Number(url.searchParams.get(k));
                const x = read("x"),
                    y = read("y"),
                    width = read("w"),
                    height = read("h");
                const src = this.recordImage;
                if (
                    width * height > 1048576 ||
                    width < 1 ||
                    height < 1 ||
                    x < 0 ||
                    y < 0 ||
                    x + width > src.width ||
                    y + height > src.height
                ) {
                    json(400, errorBody("InvalidArgument", "out_of_image", "bad crop"));
                    return true;
                }
                const pixels = src.render(src.width, src.height);
                const stride = width * src.channels,
                    part = new Uint8Array(stride * height);
                for (let i = 0; i < height; ++i) {
                    const offset = ((i + y) * src.width + x) * src.channels;
                    part.set(pixels.subarray(offset, offset + stride), i * stride);
                }
                this.imageReads.push("region 42");
                res.writeHead(200, { "Content-Type": "application/octet-stream" });
                res.end(
                    encodeOiim(
                        {
                            station: "top",
                            seq: 7,
                            frame_id: 7,
                            record: 42,
                            input,
                            type: "region",
                            x,
                            y,
                            width,
                            height,
                            channels: src.channels,
                            depth: "u8",
                            source_width: src.width,
                            source_height: src.height,
                        },
                        part,
                    ),
                );
            } else
                sendImage(
                    { station: "top", seq: 7, frame_id: 7, record: 42, input },
                    this.recordImage,
                );
            return true;
        }
        let m = /^\/api\/v1\/stations\/([^/]+)\/frames$/.exec(url.pathname);
        if (m !== null) {
            const station = decodeURIComponent(m[1] ?? "");
            json(200, { frames: (this.frames.get(station) ?? []).map((f) => f.info) });
            return true;
        }
        m = /^\/api\/v1\/stations\/([^/]+)\/frames\/(\d+)\/image$/.exec(url.pathname);
        if (m !== null) {
            const station = decodeURIComponent(m[1] ?? "");
            const seq = Number(m[2]);
            const frame = this.frames.get(station)?.find((f) => f.info.seq === seq);
            this.imageReads.push(`frame ${station} ${seq} ${url.searchParams.get("max_side")}`);
            if (frame === undefined) {
                json(404, errorBody("NotFound", "frame_gone", "the frame is gone"));
                return true;
            }
            sendImage({ station, seq, frame_id: frame.info.frame_id }, frame.image);
            return true;
        }
        if (url.pathname === "/api/v1/samples") {
            if (method === "GET") {
                json(200, { samples: this.samples.map((s) => s.info) });
                return true;
            }
            if (!engineer) {
                forbidden();
                return true;
            }
            const bytes = await readBytes(req);
            const name = url.searchParams.get("name") ?? "";
            this.uploads.push({ name, bytes: bytes.length });
            const injected = this.uploadReplies.shift();
            if (injected !== undefined) {
                json(injected.status, injected.body);
                return true;
            }
            const image = this.uploadImage;
            const info: SampleInfo = {
                id: ++this.sampleCount,
                name,
                width: image.width,
                height: image.height,
                channels: image.channels,
                depth: "u8",
                uploaded_by: who.user ?? "",
                time: TIME,
            };
            this.samples.unshift({ info, image });
            this.samples.splice(16);
            json(200, { sample: info });
            return true;
        }
        m = /^\/api\/v1\/samples\/(\d+)(\/image)?$/.exec(url.pathname);
        if (m !== null) {
            const id = Number(m[1]);
            const index = this.samples.findIndex((s) => s.info.id === id);
            if (m[2] === undefined && method === "DELETE") {
                if (!engineer) {
                    forbidden();
                    return true;
                }
                if (index >= 0) this.samples.splice(index, 1);
                res.writeHead(204).end();
                return true;
            }
            this.imageReads.push(`sample ${id} ${url.searchParams.get("max_side")}`);
            const sample = this.samples[index];
            if (m[2] === undefined || sample === undefined) {
                json(404, errorBody("NotFound", "sample_not_found", "the sample is gone"));
                return true;
            }
            sendImage({ sample: id }, sample.image);
            return true;
        }
        m = /^\/api\/v1\/stations\/([^/]+)\/flow\/try$/.exec(url.pathname);
        if (m !== null && method === "POST") {
            const station = decodeURIComponent(m[1] ?? "");
            const body = (await readJson(req)) as TryRequest;
            this.tryRequests.push({ station, body });
            this.tryInFlight++;
            this.tryMostAtOnce = Math.max(this.tryMostAtOnce, this.tryInFlight);
            try {
                if (!engineer) {
                    forbidden();
                    return true;
                }
                if (this.tryDelayMs > 0) {
                    await new Promise((resolve) => setTimeout(resolve, this.tryDelayMs));
                }
                if (this.run.state !== "stopped") {
                    json(409, errorBody("FailedPrecondition", "running", "stop the run first"));
                    return true;
                }
                const image = body.image as { frame?: number; sample?: number };
                if (
                    image.frame !== undefined &&
                    !(this.frames.get(station) ?? []).some((f) => f.info.seq === image.frame)
                ) {
                    json(404, errorBody("NotFound", "frame_gone", "the frame is gone"));
                    return true;
                }
                if (
                    image.sample !== undefined &&
                    !this.samples.some((s) => s.info.id === image.sample)
                ) {
                    json(404, errorBody("NotFound", "sample_not_found", "the sample is gone"));
                    return true;
                }
                const reply = this.tryReply(station, body);
                json(reply.status, reply.body);
                return true;
            } finally {
                this.tryInFlight--;
            }
        }
        return false;
    }

    private newLock(station: string, user: string, client: string): LockInfo {
        const n = ++this.lockCount;
        const second = String(n % 60).padStart(2, "0");
        return {
            id: `lock-${String(n).padStart(4, "0")}`,
            target: "flow",
            path: this.pathOf(station),
            stations: [station],
            user,
            client,
            acquired_at: `2026-12-11T09:30:${second}.000+08:00`,
            expires_at: `2026-12-11T09:32:${second}.000+08:00`,
        };
    }

    private broadcastLock(station: string, lock: LockInfo | null): void {
        for (const s of this.sockets) {
            s.sendJson({
                type: "lock",
                time: TIME,
                target: "flow",
                path: this.pathOf(station),
                stations: [station],
                lock,
            });
        }
    }

    // 3.7 锁定（续期）和解锁，支持按查询参数 ?id= 续期和解锁。
    private async onFlowLock(
        method: string,
        url: URL,
        station: string,
        token: string | null,
        who: { user: string | null; role: Role },
        json: (status: number, body: unknown) => void,
        res: ServerResponse,
    ): Promise<void> {
        const hasId = url.searchParams.has("id");
        const id = hasId ? (url.searchParams.get("id") ?? "") : null;
        this.lockRequests.push(`${method} ${station}`);
        this.lockCalls.push({ method, station, id });
        if (who.role === "viewer" || who.user === null) {
            json(403, {
                error: { code: "PermissionDenied", reason: "", message: "engineer required" },
            });
            return;
        }
        if (hasId && id === "") {
            json(400, errorBody("InvalidArgument", "", "id must not be empty"));
            return;
        }
        const path = this.pathOf(station);
        const held = this.flowLocks.get(path);
        const mine = held !== undefined && held.token === token;
        if (method === "DELETE") {
            if (hasId) {
                if (held === undefined || held.lock.id !== id) {
                    res.writeHead(204).end();
                    return;
                }
                if (!mine && who.role !== "admin") {
                    json(403, {
                        ...(errorBody("PermissionDenied", "locked", "not your lock") as object),
                        lock: held.lock,
                    });
                    return;
                }
                this.releaseFlowLock(station);
                res.writeHead(204).end();
                return;
            }
            if (held !== undefined && !mine && who.role !== "admin") {
                json(403, {
                    ...(errorBody("PermissionDenied", "locked", "not your lock") as object),
                    lock: held.lock,
                });
                return;
            }
            if (held !== undefined) this.releaseFlowLock(station);
            res.writeHead(204).end();
            return;
        }
        if (hasId) {
            if (held === undefined) {
                json(409, errorBody("FailedPrecondition", "lock_lost", "the lock is gone"));
                return;
            }
            if (held.lock.id !== id || !mine) {
                json(409, {
                    ...(errorBody(
                        "FailedPrecondition",
                        "locked",
                        `${held.lock.user} is editing this flow`,
                    ) as object),
                    lock: held.lock,
                });
                return;
            }
            json(200, { lock: held.lock });
            return;
        }
        if (held !== undefined && !mine) {
            json(409, {
                error: {
                    code: "FailedPrecondition",
                    reason: "locked",
                    message: `${held.lock.user} is editing this flow`,
                },
                lock: held.lock,
            });
            return;
        }
        if (held !== undefined) {
            json(200, { lock: held.lock });
            return;
        }
        const lock = this.newLock(station, who.user, "127.0.0.1");
        this.flowLocks.set(path, { lock, token });
        this.broadcastLock(station, lock);
        if (this.lockReplyGate !== null) await this.lockReplyGate;
        if (res.writableEnded || res.destroyed) return;
        json(200, { lock });
    }

    // 关服务。浏览器会预先多开连接备用，这种连接一直不发请求，server.close() 要等到它超时（60 秒）
    // 才算关完，所以剩下的 HTTP 连接直接断开。
    async dispose(): Promise<void> {
        for (const s of this.sockets) if (!s.closed) s.close(1001);
        const closed = new Promise<void>((resolve) => this.server.close(() => resolve()));
        this.server.closeAllConnections();
        await closed;
    }

    private nextSocket(): Promise<FakeSocket> {
        const waiting = this.sockets.find((s) => !s.closed && !this.taken.has(s));
        if (waiting !== undefined) {
            this.taken.add(waiting);
            return Promise.resolve(waiting);
        }
        return new Promise((resolve) => this.waiters.push(resolve));
    }

    private readonly taken = new Set<FakeSocket>();

    // 没带令牌时：本机按操作工，要求登录时为 null；认得的令牌按登记的人；不认识的为 null。
    private who(token: string | null | undefined): { user: string | null; role: Role } | null {
        if (token === null || token === undefined) {
            return this.loginRequired ? null : { user: null, role: "viewer" };
        }
        return this.tokens.get(token) ?? null;
    }

    private onUpgrade(req: IncomingMessage, socket: Socket): void {
        const key = req.headers["sec-websocket-key"];
        if (req.url !== "/api/v1/events" || typeof key !== "string") {
            socket.end("HTTP/1.1 404 Not Found\r\n\r\n");
            return;
        }
        const accept = createHash("sha1")
            .update(key + WS_GUID)
            .digest("base64");
        socket.write(
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n" +
                `Sec-WebSocket-Accept: ${accept}\r\n\r\n`,
        );
        const fake = new FakeSocket(socket);
        this.sockets.push(fake);
        const waiter = this.waiters.shift();
        if (waiter !== undefined) {
            this.taken.add(fake);
            waiter(fake);
        }
    }

    private async onRequest(req: IncomingMessage, res: ServerResponse): Promise<void> {
        const url = new URL(req.url ?? "/", "http://localhost");
        const json = (status: number, body: unknown) => {
            res.writeHead(status, { "Content-Type": "application/json" });
            res.end(JSON.stringify(body));
        };
        if (url.pathname.startsWith("/api/")) {
            const auth = req.headers.authorization;
            const token = auth?.startsWith("Bearer ") ? auth.slice(7) : null;
            if (url.pathname === "/api/v1/info") {
                json(200, {
                    service: "oi_station",
                    service_version: "0.1.0",
                    api_version: 1,
                    plugin_abi_version: 5,
                    started_at: TIME,
                    station_file_name: "一号线",
                    login_required:
                        this.loginRequired && (token === null || !this.tokens.has(token)),
                });
                return;
            }
            if (url.pathname === "/api/v1/auth/login" && req.method === "POST") {
                const body = (await readJson(req)) as { user?: unknown; password?: unknown } | null;
                const user = typeof body?.user === "string" ? body.user : "";
                const password = typeof body?.password === "string" ? body.password : "";
                const account = this.users.get(user);
                if (account === undefined || account.password !== password) {
                    json(401, errorBody("Unauthenticated", "bad_credentials", "bad credentials"));
                    return;
                }
                const issued = `tok-${user}-${++this.issuedTokens}`;
                this.tokens.set(issued, { user, role: account.role });
                json(200, { token: issued, user, role: account.role, expires_at: TIME });
                return;
            }
            if (url.pathname === "/api/v1/auth/logout" && req.method === "POST") {
                if (token !== null && this.tokens.delete(token)) {
                    for (const [p, held] of [...this.flowLocks.entries()]) {
                        if (held.token === token) {
                            this.flowLocks.delete(p);
                            for (const st of held.lock.stations) this.broadcastLock(st, null);
                        }
                    }
                }
                res.writeHead(204).end();
                return;
            }
            const who = this.who(token);
            if (who === null) {
                const reason = token === null ? "login_required" : "token_invalid";
                json(401, {
                    error: {
                        code: "Unauthenticated",
                        reason,
                        message: reason === "login_required" ? "login required" : "unknown token",
                    },
                });
                return;
            }
            if (url.pathname.startsWith("/api/v1/integration/opcua/")) {
                await this.onIntegration(req, url.pathname, who, json);
                return;
            }
            switch (url.pathname) {
                case "/api/v1/auth/me":
                    json(200, { ...who, expires_at: null, client: "127.0.0.1" });
                    return;
                case "/api/v1/run":
                    this.runReads++;
                    json(200, this.run);
                    return;
                case "/api/v1/integration":
                    this.integrationReads++;
                    json(200, this.integration);
                    return;
                case "/api/v1/integration/config":
                case "/api/v1/integration/mes/test":
                case "/api/v1/integration/mes/certificate":
                    await this.onIntegration(req, url.pathname, who, json);
                    return;
                case "/api/v1/https":
                case "/api/v1/https/certificate":
                    await this.onHttps(req, url.pathname, who.role, json);
                    return;
                case "/api/v1/acceleration":
                case "/api/v1/acceleration/runtime":
                case "/api/v1/acceleration/check":
                    await this.onAcceleration(
                        req,
                        url.pathname.slice("/api/v1/acceleration".length),
                        json,
                    );
                    return;
                case "/api/v1/uploads": {
                    let bytes = 0;
                    for await (const chunk of req) bytes += (chunk as Buffer).length;
                    this.fileUploads.push({ name: url.searchParams.get("name") ?? "", bytes });
                    json(200, { upload: { id: `up-${this.fileUploads.length}` } });
                    return;
                }
                case "/api/v1/cameras":
                    this.cameraSearches++;
                    if (this.cameraGate !== null) await this.cameraGate;
                    json(200, { drivers: this.cameraDrivers });
                    return;
                case "/api/v1/registry":
                    json(200, this.registry);
                    return;
                case "/api/v1/models":
                    json(200, { models: this.models });
                    return;
                case "/api/v1/fonts":
                    json(200, { fonts: [...this.fonts.values()].map((f) => f.info) });
                    return;
                case "/api/v1/station-file":
                case "/api/v1/station-file/lock":
                    await this.onStationFile(req, url, token, who, json, res);
                    return;
                default: {
                    const lock = /^\/api\/v1\/stations\/([^/]+)\/flow\/lock$/.exec(url.pathname);
                    if (lock !== null) {
                        const station = decodeURIComponent(lock[1] ?? "");
                        await this.onFlowLock(
                            req.method ?? "",
                            url,
                            station,
                            token,
                            who,
                            json,
                            res,
                        );
                        return;
                    }
                    const shoot = /^\/api\/v1\/stations\/([^/]+)\/trigger$/.exec(url.pathname);
                    if (shoot !== null) {
                        const station = decodeURIComponent(shoot[1] ?? "");
                        const id = this.triggers.push(station);
                        const reply = this.triggerReplies.shift();
                        json(reply?.status ?? 200, reply?.body ?? { station, trigger_id: id });
                        return;
                    }
                    if (await this.onTryRoutes(req, url, who, json, res)) return;
                    const font = /^\/api\/v1\/fonts\/([^/]+)$/.exec(url.pathname)?.[1];
                    if (font !== undefined) {
                        await this.onFont(req, decodeURIComponent(font), who, json, res);
                        return;
                    }
                    const name = /^\/api\/v1\/models\/([^/]+)$/.exec(url.pathname)?.[1];
                    const model = this.models.find(
                        (m) => m.name === decodeURIComponent(name ?? ""),
                    );
                    if (model !== undefined && req.method === "GET") {
                        json(200, {
                            model: { ...model, report: this.reports.get(model.name) ?? null },
                        });
                        return;
                    }
                    const params = /^\/api\/v1\/stations\/([^/]+)\/flow\/params$/.exec(
                        url.pathname,
                    );
                    if (params !== null && req.method === "PUT") {
                        const station = decodeURIComponent(params[1] ?? "");
                        await this.onFlowParamsPut(req, station, token, who, json);
                        return;
                    }
                    const flow = /^\/api\/v1\/stations\/([^/]+)\/flow$/.exec(url.pathname);
                    if (flow !== null) {
                        const station = decodeURIComponent(flow[1] ?? "");
                        if (req.method === "PUT") {
                            await this.onFlowPut(req, station, token, who, json);
                            return;
                        }
                        this.flowReads++;
                        const reply = this.flows.get(station) ?? missingFlowFile(station);
                        json(reply.status, reply.body);
                        return;
                    }
                    json(404, {
                        error: { code: "NotFound", reason: "", message: "no such resource" },
                    });
                    return;
                }
            }
        }
        // 界面的静态文件；没有扩展名的路径给 index.html（同 oi_station 的 --ui-dir）。
        const name = path.extname(url.pathname) === "" ? "index.html" : url.pathname.slice(1);
        const file = path.join(UI_DIST, path.normalize(name));
        if (!file.startsWith(UI_DIST)) {
            res.writeHead(404).end();
            return;
        }
        try {
            const body = await readFile(file);
            const type = CONTENT_TYPES[path.extname(file)] ?? "application/octet-stream";
            res.writeHead(200, { "Content-Type": type });
            res.end(body);
        } catch {
            res.writeHead(404).end();
        }
    }
}
