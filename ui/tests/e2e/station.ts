// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 端到端测试用的检测服务：在临时目录里写工位文件、用命令行建账号，起 build/dev 里编出的 oi_station
// （环境变量 OI_BUILD_DIR 可以改），插件目录用 bin/test_plugins（测试相机和 example_threshold），
// 界面目录用 ui/dist。监听 0.0.0.0，测试可以从本机地址以外的地址打开，当成别的电脑。

import { type ChildProcess, spawn, spawnSync } from "node:child_process";
import {
    copyFileSync,
    cpSync,
    existsSync,
    mkdirSync,
    mkdtempSync,
    rmSync,
    writeFileSync,
} from "node:fs";
import { createServer } from "node:net";
import { networkInterfaces, tmpdir } from "node:os";
import path from "node:path";

const UI_DIR = path.resolve(import.meta.dirname, "..", "..");
const REPO_DIR = path.dirname(UI_DIR);
const BUILD_DIR = process.env.OI_BUILD_DIR ?? path.join(REPO_DIR, "build", "dev");
const EXE = process.platform === "win32" ? ".exe" : "";
const STATION_BIN = path.join(BUILD_DIR, "bin", `oi_station${EXE}`);
const TEST_PLUGINS = path.join(BUILD_DIR, "bin", "test_plugins");
// 假的训练程序（tests/oi_station/fake_child.cpp）：照 script 一步一步做。
const FAKE_CHILD = path.join(BUILD_DIR, "bin", `oi_fake_child${EXE}`);
// 假的 Python（tests/python_host/fake_python.cpp）：脚本里写着什么词，它就照着做。
const FAKE_PYTHON = path.join(BUILD_DIR, "bin", `oi_fake_python${EXE}`);
const START_TIMEOUT_MS = 20_000;

export const ENGINEER = { name: "eng", password: "engineer-pass-1" };
export const ADMIN = { name: "boss", password: "admin-pass-12" };

// 测试相机的一个工位；features 是 Width、Height、PixelFormat、AcquisitionFrameRate 等。
export interface StationSpec {
    id: string;
    camera: string;
    features: Record<string, string>;
}

// 测试相机 pattern-<n> 的工位，每秒 10 帧。count_bright.json 只认单通道 8 位图：Mono8 的工位 OK、NG
// 交替（每 4 帧一个 NG），BGR8 的工位每件都是流程出错。
export function patternStation(
    id: string,
    camera: number,
    pixelFormat: "Mono8" | "BGR8" = "Mono8",
    width = 320,
    height = 240,
): StationSpec {
    return {
        id,
        camera: `pattern-${camera}`,
        features: {
            Width: String(width),
            Height: String(height),
            PixelFormat: pixelFormat,
            AcquisitionFrameRate: "10",
        },
    };
}

export const GRAY_STATION = patternStation("gray", 1);
export const COLOR_STATION = patternStation("color", 2, "BGR8");

// 挑一个没人用的端口。不能让系统分（端口 0）：系统分的都在临时端口段里（Linux 从 32768 起，macOS、Windows
// 从 49152 起），服务还没起来，浏览器往外连时就可能把它占走。
async function freePort(): Promise<number> {
    for (let i = 0; i < 100; i++) {
        const port = 20000 + Math.floor(Math.random() * 12000);
        const free = await new Promise<boolean>((resolve) => {
            const server = createServer();
            server.once("error", () => resolve(false));
            server.listen(port, "0.0.0.0", () => server.close(() => resolve(true)));
        });
        if (free) return port;
    }
    throw new Error("no free port");
}

// 本机的一个局域网 IPv4 地址（不是 127.x）。从这个地址打开页面，服务把它当成别的电脑。
export function lanAddress(): string | null {
    for (const list of Object.values(networkInterfaces())) {
        for (const a of list ?? []) {
            if (a.family === "IPv4" && !a.internal) return a.address;
        }
    }
    return null;
}

export class TestStation {
    readonly dir: string;
    readonly port: number;
    private process: ChildProcess | null = null;
    private output = "";
    private moreArgs: string[] = [];

    private constructor(dir: string, port: number) {
        this.dir = dir;
        this.port = port;
    }

    static async start(stations: StationSpec[] = [GRAY_STATION]): Promise<TestStation> {
        for (const p of [STATION_BIN, TEST_PLUGINS, path.join(UI_DIR, "dist", "index.html")]) {
            if (!existsSync(p)) {
                throw new Error(
                    `${p} is missing: build the dev preset and run npm run build first`,
                );
            }
        }
        const dir = mkdtempSync(path.join(tmpdir(), "oi-ui-e2e-"));
        copyFileSync(
            path.join(REPO_DIR, "tests", "data", "cli", "count_bright.json"),
            path.join(dir, "count_bright.json"),
        );
        const stationFile = {
            format: "openinspect.station",
            version: 1,
            name: "界面测试",
            stations: stations.map((s) => ({
                id: s.id,
                flow: "count_bright.json",
                cameras: [
                    {
                        input: "image",
                        driver: "acquire.test_pattern",
                        id: s.camera,
                        features: Object.entries(s.features).map(([name, value]) => ({
                            name,
                            value,
                        })),
                    },
                ],
            })),
        };
        writeFileSync(path.join(dir, "station.json"), JSON.stringify(stationFile, null, 2));
        const station = new TestStation(dir, await freePort());
        station.addUser(ENGINEER, "engineer");
        await station.launch();
        return station;
    }

    // 用命令行加一个账号，服务在下次登录时读。
    addUser(user: typeof ENGINEER, role: string): void {
        const users = path.join(this.dir, "users.json");
        // 密码从标准输入读（不是终端时只读一行）。
        const add = spawnSync(
            STATION_BIN,
            ["--users", users, "--add-user", user.name, "--role", role],
            { input: `${user.password}\n`, encoding: "utf8" },
        );
        if (add.status !== 0) throw new Error(`cannot add the test user: ${add.stderr}`);
    }

    // 用命令行删一个账号。
    removeUser(name: string): void {
        const users = path.join(this.dir, "users.json");
        const remove = spawnSync(STATION_BIN, ["--users", users, "--remove-user", name], {
            encoding: "utf8",
        });
        if (remove.status !== 0) throw new Error(`cannot remove the user: ${remove.stderr}`);
    }

    url(host = "127.0.0.1"): string {
        return `http://${host}:${this.port}/`;
    }

    // 停掉再在同一个端口上起来：令牌只在服务的内存里，重启以后都作废。
    async restart(): Promise<void> {
        await this.stop();
        await this.launch();
    }

    // 不经过页面，用接口登录，返回令牌。
    async login(user = ENGINEER): Promise<string> {
        const res = await fetch(`${this.url()}api/v1/auth/login`, {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({ user: user.name, password: user.password }),
        });
        if (!res.ok) throw new Error(`login failed: HTTP ${res.status} ${await res.text()}`);
        return ((await res.json()) as { token: string }).token;
    }

    // 不经过页面，用接口开始或停止运行（要工程师的令牌）。
    async control(action: "start" | "stop", token: string): Promise<void> {
        const res = await fetch(`${this.url()}api/v1/run/${action}`, {
            method: "POST",
            headers: { Authorization: `Bearer ${token}` },
        });
        if (!res.ok)
            throw new Error(`run/${action} failed: HTTP ${res.status} ${await res.text()}`);
    }

    get trainingDir(): string {
        return path.join(this.dir, "data", "training");
    }

    // 当成装好了训练环境的电脑，Python 是假的训练程序。服务每次都现读 training.json，不用重启。
    async installTraining(): Promise<void> {
        mkdirSync(path.join(this.trainingDir, "jobs"), { recursive: true });
        writeFileSync(
            path.join(this.dir, "data", "training.json"),
            JSON.stringify({
                format: "openinspect.training",
                version: 1,
                dir: this.trainingDir,
                python: FAKE_CHILD,
            }),
        );
    }

    // 当成安装时勾了“模型训练”的电脑：能装训练环境，uv 是假的训练程序。加上管理员，重新起服务。
    async addTrainingTools(): Promise<void> {
        const tools = path.join(this.dir, "training-tools");
        mkdirSync(path.join(tools, "oi_tools"), { recursive: true });
        mkdirSync(path.join(this.trainingDir, "jobs"), { recursive: true });
        const manifest = { version: "p1", python: "3.12.16", packages: [{ size: 1024 }] };
        writeFileSync(
            path.join(tools, "oi_tools", "training_packages.json"),
            JSON.stringify(manifest),
        );
        cpSync(FAKE_CHILD, path.join(tools, `uv${EXE}`));
        this.addUser(ADMIN, "admin");
        this.moreArgs = ["--training-tools", tools];
        await this.restart();
    }

    // 当成安装时勾了“Python 算子”的电脑，Python 是假的；broken 是装了但起不来。加上管理员，重新起服务。
    async addPython(broken = false): Promise<void> {
        this.addUser(ADMIN, "admin");
        this.moreArgs = ["--python", broken ? FAKE_CHILD : FAKE_PYTHON];
        await this.restart();
    }

    // 脚本目录里的一个文件。
    scriptPath(name: string): string {
        return path.join(this.dir, "python", `${name}.py`);
    }

    // 不经过页面，存一个 Python 算子（要管理员的令牌）；已经有的换掉。
    async saveScript(name: string, source: string, token: string): Promise<void> {
        const url = `${this.url()}api/v1/python/operators/${name}`;
        const headers = { Authorization: `Bearer ${token}`, "Content-Type": "application/json" };
        const etag = (await fetch(url, { headers })).headers.get("ETag");
        const res = await fetch(url, {
            method: "PUT",
            headers: {
                ...headers,
                ...(etag === null ? { "If-None-Match": "*" } : { "If-Match": etag }),
            },
            body: JSON.stringify({ source }),
        });
        if (!res.ok) throw new Error(`PUT ${url}: ${res.status} ${await res.text()}`);
    }

    // 当成下好了标注助手的一个权重；空的文件助手打不开。
    addAnnotatorWeights(model: string, content = "weights"): void {
        mkdirSync(path.join(this.trainingDir, "weights"), { recursive: true });
        writeFileSync(path.join(this.trainingDir, "weights", `${model}.safetensors`), content);
    }

    // 之后开始的任务照着做的步骤。
    setTrainingScript(steps: Record<string, unknown>[]): void {
        writeFileSync(path.join(this.trainingDir, "jobs", "script.json"), JSON.stringify(steps));
    }

    // 不经过页面，用接口开始一个训练任务（要工程师的令牌）。
    async startJob(body: Record<string, unknown>, token: string): Promise<void> {
        const res = await fetch(`${this.url()}api/v1/training/jobs`, {
            method: "POST",
            headers: { Authorization: `Bearer ${token}`, "Content-Type": "application/json" },
            body: JSON.stringify(body),
        });
        if (!res.ok) throw new Error(`job failed: HTTP ${res.status} ${await res.text()}`);
    }

    // 不经过页面，加一个检查通过的数据集（标好的图片）。假的训练程序给什么 summary，服务就信什么。
    // summary 里有 defect_images 的是良品图，否则是标好的图。
    async addDataset(name: string, summary: Record<string, unknown>, token: string): Promise<void> {
        const labeled = !("defect_images" in summary);
        const base = `${this.url()}api/v1/training/datasets`;
        const call = async (method: string, url: string, body: string) => {
            const res = await fetch(url, {
                method,
                headers: {
                    Authorization: `Bearer ${token}`,
                    "Content-Type":
                        method === "PUT" ? "application/octet-stream" : "application/json",
                },
                ...(method === "GET" ? {} : { body }),
            });
            if (!res.ok) throw new Error(`${method} ${url}: ${res.status} ${await res.text()}`);
            return res;
        };
        const own = `${base}/${encodeURIComponent(name)}`;
        await call(
            "POST",
            base,
            JSON.stringify({ name, kind: labeled ? "labeled" : "good_defect" }),
        );
        await call("PUT", `${own}/files?path=${labeled ? "result.json" : "good/1.png"}`, "{}");
        this.setTrainingScript([
            {
                say: {
                    type: "result",
                    result: { ok: true, summary, problem_count: 0, problems: [] },
                },
            },
        ]);
        await this.startJob({ kind: "check_dataset", dataset: name }, token);
        for (;;) {
            const { dataset } = (await (await call("GET", own, "")).json()) as {
                dataset: { state: string };
            };
            if (dataset.state === "ready") return;
            if (dataset.state !== "checking") throw new Error(`the dataset is ${dataset.state}`);
            await new Promise((resolve) => setTimeout(resolve, 50));
        }
    }

    async dispose(): Promise<void> {
        await this.stop();
        rmSync(this.dir, { recursive: true, force: true });
    }

    // 起服务（start 和 restart 里用；测试断线时先 stop 再 launch）。
    launch(): Promise<void> {
        const args = [
            path.join(this.dir, "station.json"),
            ...["--plugins", TEST_PLUGINS, "--ui-dir", path.join(UI_DIR, "dist")],
            ...[
                "--users",
                path.join(this.dir, "users.json"),
                "--data-dir",
                path.join(this.dir, "data"),
            ],
            ...["--listen", "0.0.0.0", "--port", String(this.port)],
            ...this.moreArgs,
        ];
        const child = spawn(STATION_BIN, args, { stdio: ["ignore", "pipe", "pipe"] });
        this.process = child;
        return new Promise((resolve, reject) => {
            const timer = setTimeout(() => {
                reject(new Error(`oi_station did not start:\n${this.output}`));
            }, START_TIMEOUT_MS);
            const onData = (chunk: Buffer) => {
                this.output += chunk.toString("utf8");
                if (this.output.includes("listening on")) {
                    clearTimeout(timer);
                    resolve();
                }
            };
            child.stdout?.on("data", onData);
            child.stderr?.on("data", onData);
            child.once("exit", (code) => {
                clearTimeout(timer);
                reject(new Error(`oi_station exited with ${code}:\n${this.output}`));
            });
        });
    }

    // 停掉服务，临时目录留着。
    async stop(): Promise<void> {
        const child = this.process;
        this.process = null;
        this.output = "";
        if (child === null || child.exitCode !== null) return;
        const exited = new Promise<void>((resolve) => child.once("exit", () => resolve()));
        child.kill(); // Linux、macOS 上是 SIGTERM，服务正常退出
        await exited;
    }
}
