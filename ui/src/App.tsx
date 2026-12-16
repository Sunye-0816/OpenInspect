// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 页面框架：先读服务信息和当前身份；别的电脑来的先登录；能看了以后连 WebSocket，按推送更新运行状态、
// 每个工位这一件的结果、每秒的统计和预览图。

import {
    lazy,
    Suspense,
    useCallback,
    useEffect,
    useMemo,
    useRef,
    useState,
    useSyncExternalStore,
} from "react";
import { api, getToken, onTokenRejected, setToken, subscribeToken } from "./api/client";
import { ApiError, describeError } from "./api/errors";
import type { LockInfo, Me, RunState, ServiceInfo } from "./api/types";
import { ConfirmDialog } from "./components/ConfirmDialog";
import { InfoView } from "./components/InfoView";
import { LoginDialog, LoginPage } from "./components/LoginForm";
import { RunView } from "./components/RunView";
import { type RunAction, TopBar, type View } from "./components/TopBar";
import { type ConnectionStatus, LiveClient } from "./live/liveClient";
import type { ServerMessage } from "./live/messages";
import { PreviewStore } from "./live/previewStore";
import { applyLockMessage } from "./flow/locks";
import { applyMessage } from "./live/runState";
import { LiveStore } from "./live/stationLive";
import { isLocalClient, liveSubscription } from "./live/subscription";

// 流程页带着 React Flow，单独打包，打开流程页时才下载：只看运行画面的电脑不用加载它。
const FlowView = lazy(() => import("./components/FlowView").then((m) => ({ default: m.FlowView })));

// loading：正在读；login：别的电脑来的，要先登录；ready：能看了；offline：连不上服务，过一会儿再试。
type Phase = "loading" | "login" | "ready" | "offline";

const RETRY_LOAD_MS = 3000;
const SESSION_LOST = "登录已失效（服务可能重启过），请重新登录";
// 订阅变了（格子大小变了、切换页面）以后等这么久再发，拖动窗口时不连着发。
const SUBSCRIBE_DELAY_MS = 150;

function subscribeVisibility(listener: () => void): () => void {
    document.addEventListener("visibilitychange", listener);
    return () => document.removeEventListener("visibilitychange", listener);
}

function pageVisible(): boolean {
    return document.visibilityState !== "hidden";
}

// 开始失败时服务把原因记进 last_error，运行画面上会显示；这里只提示没记进去的：连不上、没权限、
// 状态不对（已经在运行、正在开始）。令牌被拒绝的由 onTokenRejected 提示。
function runFailureNotice(e: unknown, action: RunAction): string | null {
    const what = action === "start" ? "开始运行失败" : "停止运行失败";
    if (!(e instanceof ApiError)) return `${what}：${String(e)}`;
    if (e.status === 401) return null;
    if (action === "start" && e.status !== 0 && e.status !== 403 && e.status !== 409) return null;
    return `${what}：${describeError(e)}`;
}

export function App() {
    const token = useSyncExternalStore(subscribeToken, getToken);
    const visible = useSyncExternalStore(subscribeVisibility, pageVisible);
    const [phase, setPhase] = useState<Phase>("loading");
    const [info, setInfo] = useState<ServiceInfo | null>(null);
    const [me, setMe] = useState<Me | null>(null);
    const [run, setRun] = useState<RunState | null>(null);
    // 是否已收到当前这条 WebSocket 连接的 welcome：连上之前和断线重连期间为 false，
    // 流程页把运行状态视为未知，禁掉保存和试跑，避免在未知或过期状态下发请求。
    const [runConfirmed, setRunConfirmed] = useState(false);
    // 读运行状态、启停请求和重新连接时的 welcome 共用一个序号。只用最新的回复，
    // 免得“正在停止”的旧快照迟到，盖掉已经推来的“已停止”。
    const runVersion = useRef(0);
    const refreshRun = useCallback(() => {
        const version = ++runVersion.current;
        api.run().then(
            (snapshot) => {
                if (version === runVersion.current) setRun(snapshot);
            },
            () => undefined,
        );
    }, []);
    const [connection, setConnection] = useState<ConnectionStatus | null>(null);
    const [view, setView] = useState<View>("run");
    const [loginOpen, setLoginOpen] = useState(false);
    const [notice, setNotice] = useState<string | null>(null);
    const [pending, setPending] = useState<RunAction | null>(null);
    const [loads, setLoads] = useState(0); // 加一就重新读服务信息和身份
    // 流程页选中的工位，切换页面后还记着。
    const [flowStation, setFlowStation] = useState<string | null>(null);
    // 收到 config_changed（别人改了工位文件或流程）就加一，流程页重新读。
    const [configChanges, setConfigChanges] = useState(0);
    // 收到工位文件变更（what === "station_file"）就加一，编辑中保留草稿并重读流程路径和共用名单。
    const [stationFileChanges, setStationFileChanges] = useState(0);
    // 每次收到 welcome（含断线重连）就加一，试跑面板据此重读并核对留帧。
    const [welcomes, setWelcomes] = useState(0);
    // 服务上现在的锁：welcome 给全部，之后按 lock 消息改。
    const [locks, setLocks] = useState<readonly LockInfo[]>([]);
    // 流程页有没保存的改动时，换页面、退出登录先确认：等确认的操作。
    const [flowDirty, setFlowDirty] = useState(false);
    const [leave, setLeave] = useState<{ view: View } | { logout: true } | null>(null);
    // 每件的结果和预览图来得快，不放进 React 的状态，由这两个对象攒着、每一帧画一次。
    const [liveStore] = useState(() => new LiveStore());
    const [previewStore] = useState(() => new PreviewStore());
    const [previewSide, setPreviewSide] = useState(0);
    const clientRef = useRef<LiveClient | null>(null);

    const reload = useCallback(() => setLoads((n) => n + 1), []);

    // HTTP 请求的令牌被拒绝：client.ts 已经清掉令牌，下面的读取会按没登录重来。
    useEffect(() => onTokenRejected((e) => setNotice(describeError(e))), []);

    useEffect(() => previewStore.onLongestSideChange(setPreviewSide), [previewStore]);

    // 读服务信息和当前身份。令牌变了（登录、退出、被拒绝）也重新读。
    useEffect(() => {
        let cancelled = false;
        let timer: ReturnType<typeof setTimeout> | undefined;
        async function load() {
            try {
                const i = await api.info();
                if (cancelled) return;
                setInfo(i);
                if (i.login_required) {
                    setMe(null);
                    setPhase("login");
                    return;
                }
                const m = await api.me();
                if (cancelled) return;
                setMe(m);
                setPhase("ready");
            } catch (e) {
                if (cancelled) return;
                if (e instanceof ApiError && e.code === "Unauthenticated") {
                    // 令牌被拒绝时令牌一清空就会再读；要先登录的直接去登录。
                    if (e.reason === "login_required") setPhase("login");
                    return;
                }
                setPhase("offline");
                timer = setTimeout(reload, RETRY_LOAD_MS);
            }
        }
        void load();
        return () => {
            cancelled = true;
            if (timer !== undefined) clearTimeout(timer);
        };
    }, [loads, token, reload]);

    const onMessage = useCallback(
        (m: ServerMessage) => {
            if (m.type === "welcome") {
                ++runVersion.current;
                setRunConfirmed(true);
                setWelcomes((n) => n + 1);
            }
            setRun((r) => applyMessage(r, m));
            setLocks((l) => applyLockMessage(l, m));
            liveStore.apply(m);
            if (m.type === "cycle") previewStore.addCycle(m);
            if (m.type === "run_state" || m.type === "config_changed") {
                // 工位可能变了（换了工位文件、开始了新的一次运行），以服务为准再读一次。
                refreshRun();
            }
            if (m.type === "config_changed") {
                setConfigChanges((n) => n + 1);
                if (m.what === "station_file") {
                    setStationFileChanges((n) => n + 1);
                    api.info().then(setInfo, () => undefined);
                }
            }
        },
        [liveStore, previewStore, refreshRun],
    );

    // 要订阅什么：预览图的大小按格子的实际像素，本机和别的电脑上限不同；不在运行画面、页面看不见时不要图。
    const local = me !== null && isLocalClient(me.client);
    const showPreview = view === "run" && visible;
    const subscription = useMemo(
        () => liveSubscription({ local, showPreview, previewSide }),
        [local, showPreview, previewSide],
    );
    const subscriptionKey = JSON.stringify(subscription);
    const subscriptionRef = useRef(subscription);

    useEffect(() => {
        subscriptionRef.current = subscription;
        const timer = setTimeout(
            () => clientRef.current?.subscribe(subscription),
            SUBSCRIBE_DELAY_MS,
        );
        return () => clearTimeout(timer);
        // 内容一样的订阅不重发，所以只看 subscriptionKey，不看每次新建的 subscription 对象。
    }, [subscriptionKey]);

    // 能看了就连 WebSocket；令牌变了就用新令牌重连。
    useEffect(() => {
        if (phase !== "ready") return;
        const client = new LiveClient({
            onStatus: (status) => {
                setConnection(status);
                if (status.state !== "open") setRunConfirmed(false);
                if (status.state !== "rejected") return;
                // 连接期间令牌作废（服务重启过、过期、退出登录）：按没登录重来。
                if (getToken() !== null) {
                    setNotice(SESSION_LOST);
                    setToken(null);
                } else {
                    reload();
                }
            },
            onMessage,
            onPreview: (header, bitmap) => previewStore.push(header, bitmap),
        });
        clientRef.current = client;
        client.connect(token, subscriptionRef.current);
        return () => {
            ++runVersion.current;
            clientRef.current = null;
            client.close();
            setConnection(null);
            setRunConfirmed(false);
        };
    }, [phase, token, onMessage, reload, previewStore]);

    async function logout() {
        try {
            await api.logout();
        } catch {
            // 连不上服务时令牌也已经在本地清掉了。
        }
    }

    // 开始、停止都等服务做完才返回，期间按钮变灰；状态的变化 WebSocket 也会推。
    async function control(action: RunAction) {
        const version = ++runVersion.current;
        setPending(action);
        try {
            const snapshot = await (action === "start" ? api.startRun() : api.stopRun());
            if (version === runVersion.current) setRun(snapshot);
        } catch (e) {
            const text = runFailureNotice(e, action);
            if (text !== null) setNotice(text);
            if (version === runVersion.current) refreshRun();
        } finally {
            setPending(null);
        }
    }

    const ready = phase === "ready" && info !== null && me !== null;
    // 和服务断开了：画面留着不清空，整页盖一层提示。
    const disconnected = ready && connection?.state === "retrying";
    return (
        <div className="app">
            <TopBar
                info={info}
                me={ready ? me : null}
                run={ready ? run : null}
                connection={ready ? connection : null}
                view={ready ? view : null}
                pending={pending}
                onView={(v) => (flowDirty && v !== view ? setLeave({ view: v }) : setView(v))}
                onRun={(action) => void control(action)}
                onLogin={() => setLoginOpen(true)}
                onLogout={() => (flowDirty ? setLeave({ logout: true }) : void logout())}
            />
            {notice !== null && (
                <div className="notice" role="status" data-testid="notice">
                    <span>{notice}</span>
                    <button type="button" onClick={() => setNotice(null)}>
                        知道了
                    </button>
                </div>
            )}
            <div className="content">
                <main>
                    {phase === "loading" && <p className="placeholder">正在连接检测服务…</p>}
                    {phase === "offline" && (
                        <p className="error">连不上检测服务，过几秒自动再试。</p>
                    )}
                    {phase === "login" && <LoginPage onDone={() => setNotice(null)} />}
                    {ready && view === "run" && (
                        <RunView run={run} live={liveStore} previews={previewStore} />
                    )}
                    {/* 令牌变了（登录、退出、被拒绝）就重新读。 */}
                    {ready && view === "flow" && (
                        <Suspense fallback={<p className="placeholder">正在加载流程页…</p>}>
                            <FlowView
                                key={token ?? ""}
                                station={flowStation}
                                onStation={setFlowStation}
                                reloadKey={configChanges}
                                stationFileKey={stationFileChanges}
                                welcomeCount={welcomes}
                                locks={locks}
                                runState={runConfirmed ? (run?.state ?? null) : null}
                                canEdit={me.role !== "viewer"}
                                onDirtyChange={setFlowDirty}
                            />
                        </Suspense>
                    )}
                    {ready && view === "info" && <InfoView key={token ?? ""} info={info} />}
                </main>
                {disconnected && (
                    <div className="disconnected" role="alert" data-testid="disconnected">
                        <span>和检测服务断开，正在重连</span>
                    </div>
                )}
            </div>
            {loginOpen && ready && (
                <LoginDialog
                    onDone={() => {
                        setLoginOpen(false);
                        setNotice(null);
                    }}
                    onCancel={() => setLoginOpen(false)}
                />
            )}
            {leave !== null && (
                <ConfirmDialog
                    title={"logout" in leave ? "退出登录" : "离开流程页"}
                    message={
                        "logout" in leave
                            ? "流程有改动还没保存，退出登录会丢掉这些改动。"
                            : "流程有改动还没保存，离开流程页会丢掉这些改动。"
                    }
                    confirmText="丢掉改动"
                    onConfirm={() => {
                        setLeave(null);
                        if ("logout" in leave) void logout();
                        else setView(leave.view);
                    }}
                    onCancel={() => setLeave(null)}
                />
            )}
        </div>
    );
}
