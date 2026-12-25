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
import type { LockInfo, LoginResult, Me, RunState, ServiceInfo } from "./api/types";
import { AccountsView } from "./components/AccountsView";
import { ConfirmDialog } from "./components/ConfirmDialog";
import { RecordsView } from "./components/RecordsView";
import { InfoView } from "./components/InfoView";
import { IntegrationView } from "./components/IntegrationView";
import { LoginDialog, LoginPage } from "./components/LoginForm";
import { ModelsPage } from "./components/ModelsPage";
import { RunView } from "./components/RunView";
import { type RunAction, TopBar, type View } from "./components/TopBar";
import { type ConnectionStatus, LiveClient } from "./live/liveClient";
import type { ServerMessage } from "./live/messages";
import type { FlowConfigEvent } from "./flow/liveParams";
import { publishReplay } from "./flow/replay";
import { PreviewStore } from "./live/previewStore";
import { applyLockMessage } from "./flow/locks";
import { applyMessage } from "./live/runState";
import { LiveStore } from "./live/stationLive";
import { isLocalClient, liveSubscription } from "./live/subscription";
import { fontsChanged } from "./fontList";
import { modelsChanged } from "./modelList";
import { pythonChanged } from "./pythonList";
import { trainingReconnected, updateJob } from "./trainingJob";
import { accelerationReconnected, updateAcceleration, updateGpuCheck } from "./accelerationState";

// 流程页带着 React Flow，单独打包，打开流程页时才下载：只看运行画面的电脑不用加载它。
const FlowView = lazy(() => import("./components/FlowView").then((m) => ({ default: m.FlowView })));

// loading：正在读；login：别的电脑来的，要先登录；ready：能看了；offline：连不上服务，过一会儿再试。
type Phase = "loading" | "login" | "ready" | "offline";

const RETRY_LOAD_MS = 3000;
const SESSION_LOST = "登录已失效（服务重启过，或者账号改了），请重新登录";
const SESSION_LOST_DRAFT = "登录已失效（服务重启过，或者账号改了）。重新登录后接着改，改动还留着。";
// 订阅变了（格子大小变了、切换页面）以后等这么久再发，拖动窗口时不连着发。
const SUBSCRIBE_DELAY_MS = 150;

// script：到模型页去看哪一个 Python 算子。
interface Destination {
    view: View;
    script?: string;
}

type LeaveAction =
    Destination | { logout: true } | { switchLogin: LoginResult } | { cancelRelogin: true };

// page：有没保存的改动的那一页。
function leaveDialogText(leave: LeaveAction, page: View): { title: string; message: string } {
    const [name, unsaved] =
        page === "integration"
            ? ["对接页", "对接设置有改动还没保存"]
            : page === "models"
              ? ["模型页", "Python 脚本有改动还没保存"]
              : page === "run"
                ? ["运行页", "调参数栏里有改动还没应用"]
                : ["流程页", "流程有改动还没保存"];
    if ("logout" in leave) {
        return { title: "退出登录", message: `${unsaved}，退出登录会丢掉这些改动。` };
    }
    if ("view" in leave) {
        return { title: `离开${name}`, message: `${unsaved}，离开${name}会丢掉这些改动。` };
    }
    if ("switchLogin" in leave) {
        return {
            title: "换账号登录",
            message: `${unsaved}，换用 ${leave.switchLogin.user} 登录会丢掉这些改动。`,
        };
    }
    return { title: "取消重新登录", message: `${unsaved}，不重新登录会丢掉这些改动。` };
}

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

const isHttpsRequired = (e: unknown) => e instanceof ApiError && e.reason === "https_required";

export function App() {
    const token = useSyncExternalStore(subscribeToken, getToken);
    useEffect(() => subscribeToken(() => publishReplay(undefined)), []);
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
    // stats 不带窗口实测值。只在运行中的接线多相机工位定期读取，不覆盖推送的计数和相机事件。
    const watchPairing = run?.state === "running" && run.stations.some((s) => s.pairing);
    useEffect(() => {
        if (!watchPairing) return;
        let done = false;
        let busy = false;
        const timer = setInterval(async () => {
            if (busy || document.hidden) return;
            busy = true;
            const version = runVersion.current;
            try {
                const snapshot = await api.run();
                if (!done && version === runVersion.current)
                    setRun(
                        (r) =>
                            r && {
                                ...r,
                                stations: r.stations.map((s) => {
                                    const pairing = snapshot.stations.find(
                                        (x) => x.id === s.id,
                                    )?.pairing;
                                    return pairing ? { ...s, pairing } : s;
                                }),
                            },
                    );
            } catch {
                /* 连接状态由 WebSocket 显示。 */
            } finally {
                busy = false;
            }
        }, 2000);
        return () => {
            done = true;
            clearInterval(timer);
        };
    }, [watchPairing]);
    const [connection, setConnection] = useState<ConnectionStatus | null>(null);
    const [{ view, script }, setPlace] = useState<Destination>({ view: "run" });
    const setView = useCallback((to: View) => setPlace({ view: to }), []);
    const [loginOpen, setLoginOpen] = useState(false);
    const [notice, setNotice] = useState<string | null>(null);
    const [pending, setPending] = useState<RunAction | null>(null);
    const [loads, setLoads] = useState(0); // 加一就重新读服务信息和身份
    // 流程页选中的工位，切换页面后还记着。
    const [flowRecord, setFlowRecord] = useState<number>();
    useEffect(() => {
        if (view !== "flow") setFlowRecord(undefined);
    }, [view]);
    const [flowStation, setFlowStation] = useState<string | null>(null);
    // 收到 config_changed（别人改了工位文件或流程）就加一，流程页重新读。
    const [configChanges, setConfigChanges] = useState(0);
    // 收到工位文件变更（what === "station_file"）就加一，编辑中保留草稿并重读流程路径和共用名单。
    const [stationFileChanges, setStationFileChanges] = useState(0);
    // 最近一次流程变更推送（what === "flow"），供运行画面“调参数”栏判断外部改动。
    const [flowConfigEvent, setFlowConfigEvent] = useState<FlowConfigEvent | null>(null);
    // 注册表可能变了（存了、删了 Python 算子，服务重启过）就加一，流程页重新读。
    const [registryChanges, setRegistryChanges] = useState(0);
    // 对接的状态和设置要重新读：连上服务、有人改了对接设置就加一。
    const [integrationKey, setIntegrationKey] = useState(0);
    // 每次收到 welcome（含断线重连）就加一，试跑面板据此重读并核对留帧。
    const [welcomes, setWelcomes] = useState(0);
    // 服务上现在的锁：welcome 给全部，之后按 lock 消息改。
    const [locks, setLocks] = useState<readonly LockInfo[]>([]);
    // 流程页、对接页、模型页（Python 脚本）有没保存的改动时，换页面、退出登录、换账号或取消重登先确认：等确认的操作。
    const [dirty, setDirty] = useState(false);
    const [leave, setLeave] = useState<LeaveAction | null>(null);
    // 运行画面的调参数栏里有没应用的改动。和 dirty 分开：登录失效时运行画面不能停在那里等重新登录。
    const [paramsUnsaved, setParamsUnsaved] = useState(false);
    // 流程页、对接页、模型页的实例代次：需要重建（登录、退出、无改动失效、丢掉草稿）时加一；同账号重登保留草稿时不加。
    const [editEpoch, setEditEpoch] = useState(0);
    // 有未保存改动时登录失效：记下原用户名，不重建页面、不切登录页，等重新登录或确认丢掉。
    const [authHold, setAuthHold] = useState<{ user: string } | null>(null);
    const authHoldRef = useRef<{ user: string } | null>(null);
    const loggingOutRef = useRef(false);
    const dirtyRef = useRef(false);
    const meRef = useRef(me);
    meRef.current = me;
    // 每件的结果和预览图来得快，不放进 React 的状态，由这两个对象攒着、每一帧画一次。
    const [liveStore] = useState(() => new LiveStore());
    const [previewStore] = useState(() => new PreviewStore());
    const [previewSide, setPreviewSide] = useState(0);
    const clientRef = useRef<LiveClient | null>(null);

    const reload = useCallback(() => setLoads((n) => n + 1), []);

    // 确认放弃暂存草稿后，按没登录重来（本机回到操作工，要求登录时切到登录页）。
    const discardHeldAuth = useCallback(
        (nextView?: View) => {
            authHoldRef.current = null;
            dirtyRef.current = false;
            setAuthHold(null);
            setDirty(false);
            setLoginOpen(false);
            setLeave(null);
            setNotice(null);
            setEditEpoch((n) => n + 1);
            if (nextView !== undefined) setView(nextView);
            setPhase("loading");
            reload();
        },
        [reload],
    );

    const handleDirtyChange = useCallback(
        (dirty: boolean) => {
            dirtyRef.current = dirty;
            setDirty(dirty);
            if (!dirty && authHoldRef.current !== null) discardHeldAuth();
        },
        [discardHeldAuth],
    );

    // 令牌被拒绝（HTTP 401 或 WebSocket 4401）：有未保存改动时留着草稿并弹登录框，否则按原样重置。
    const handleSessionExpired = useCallback((fallbackNotice: string) => {
        if (authHoldRef.current !== null || loggingOutRef.current) return;
        const user = meRef.current?.user ?? null;
        if (dirtyRef.current && user !== null) {
            const hold = { user };
            authHoldRef.current = hold;
            setAuthHold(hold);
            setLocks([]);
            setLeave(null);
            setNotice(null);
            setLoginOpen(true);
            return;
        }
        setNotice(fallbackNotice);
        setEditEpoch((n) => n + 1);
    }, []);

    // HTTP 请求的令牌被拒绝：client.ts 先通知这里（决定是否保留草稿），再清掉令牌。
    useEffect(
        () => onTokenRejected((e) => handleSessionExpired(describeError(e))),
        [handleSessionExpired],
    );

    useEffect(() => previewStore.onLongestSideChange(setPreviewSide), [previewStore]);

    // 读服务信息和当前身份。令牌变了（登录、退出、被拒绝）也重新读；暂存草稿等重登期间暂停。
    useEffect(() => {
        if (authHold !== null && token === null) return;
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
                if (isHttpsRequired(e)) {
                    location.reload(); // 服务会转到加密的地址
                    return;
                }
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
    }, [loads, token, authHold, reload]);

    const onMessage = useCallback(
        (m: ServerMessage) => {
            if (m.type === "welcome") {
                ++runVersion.current;
                setRunConfirmed(true);
                setWelcomes((n) => n + 1);
                setIntegrationKey((n) => n + 1);
            }
            setRun((r) => applyMessage(r, m));
            setLocks((l) => applyLockMessage(l, m));
            liveStore.apply(m);
            if (m.type === "welcome" || (m.type === "run_state" && m.state === "starting"))
                previewStore.resetParts();
            if (m.type === "cycle") previewStore.addCycle(m);
            if (m.type === "replay") publishReplay(m.replay);
            if (m.type === "training_job") updateJob(m.job);
            if (m.type === "welcome") trainingReconnected();
            if (m.type === "acceleration") updateAcceleration(m.acceleration);
            if (m.type === "acceleration_check") updateGpuCheck(m.check);
            if (m.type === "welcome") accelerationReconnected();
            // 流程、工位文件改了，“用在工位”也跟着变。
            if (
                m.type === "models_changed" ||
                m.type === "config_changed" ||
                m.type === "welcome"
            ) {
                modelsChanged();
            }
            if (m.type === "fonts_changed" || m.type === "config_changed" || m.type === "welcome") {
                fontsChanged();
            }
            if (
                m.type === "python_changed" ||
                m.type === "config_changed" ||
                m.type === "run_state" ||
                m.type === "welcome"
            ) {
                pythonChanged();
            }
            if (m.type === "python_changed" || m.type === "welcome") {
                setRegistryChanges((n) => n + 1);
            }
            if (m.type === "config_changed" && (m.what === "integration" || m.what === "https")) {
                setIntegrationKey((n) => n + 1);
                return;
            }
            if (m.type === "run_state" || m.type === "config_changed") {
                // 工位可能变了（换了工位文件、开始了新的一次运行），以服务为准再读一次。
                refreshRun();
            }
            if (m.type === "config_changed") {
                setConfigChanges((n) => n + 1);
                if (m.what === "flow") {
                    setFlowConfigEvent((prev) => ({
                        seq: (prev?.seq ?? 0) + 1,
                        stations: m.stations,
                        revision: m.revision,
                        by: m.by,
                    }));
                }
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

    // 能看了就连 WebSocket；令牌变了就用新令牌重连；暂存草稿等重登期间断开不重连。
    useEffect(() => {
        if (phase !== "ready" || (authHold !== null && token === null)) return;
        const client = new LiveClient({
            onStatus: (status) => {
                setConnection(status);
                if (status.state !== "open") setRunConfirmed(false);
                if (status.state === "retrying") {
                    // 服务改成只收加密的连接以后，从 http:// 打开着的页面连不回去，刷新一次就转到加密的地址。
                    api.info().catch((e: unknown) => {
                        if (isHttpsRequired(e) && !dirtyRef.current) location.reload();
                    });
                }
                if (status.state !== "rejected") return;
                // 连接期间令牌作废（服务重启过、过期、账号改了、退出登录）：有未保存改动时保留草稿，否则按没登录重来。
                if (getToken() !== null) {
                    handleSessionExpired(SESSION_LOST);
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
    }, [phase, token, authHold, handleSessionExpired, onMessage, reload, previewStore]);

    async function logout() {
        loggingOutRef.current = true;
        dirtyRef.current = false;
        setDirty(false);
        try {
            await api.logout();
        } catch {
            // 连不上服务时令牌也已经在本地清掉了。
        } finally {
            loggingOutRef.current = false;
            setEditEpoch((n) => n + 1);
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
    const authPaused = authHold !== null;
    // 和服务断开了：画面留着不清空，整页盖一层提示。
    const disconnected = ready && !authPaused && connection?.state === "retrying";
    const leaveDialog = leave === null ? null : leaveDialogText(leave, view);
    // 有没保存的改动时先确认。
    const goTo = (to: Destination) => (dirty || paramsUnsaved ? setLeave(to) : setPlace(to));

    return (
        <div className="app">
            <TopBar
                info={info}
                me={ready ? me : null}
                run={ready ? run : null}
                connection={ready ? (authPaused ? { state: "rejected" } : connection) : null}
                view={ready ? view : null}
                pending={pending}
                authExpired={authPaused}
                onView={(v) => {
                    if (v !== view) goTo({ view: v });
                }}
                onRun={(action) => void control(action)}
                onLogin={() => setLoginOpen(true)}
                onLogout={() =>
                    dirty || paramsUnsaved ? setLeave({ logout: true }) : void logout()
                }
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
                    {phase === "login" && (
                        <LoginPage
                            onDone={() => {
                                setNotice(null);
                                setEditEpoch((n) => n + 1);
                            }}
                        />
                    )}
                    {ready && view === "run" && (
                        <RunView
                            run={run}
                            live={liveStore}
                            previews={previewStore}
                            integrationKey={integrationKey}
                            canShoot={me.role !== "viewer"}
                            locks={locks}
                            flowConfigEvent={flowConfigEvent}
                            authPaused={authPaused}
                            onUnsavedChange={setParamsUnsaved}
                        />
                    )}
                    {/* 仅在需要重置（登录、退出、无改动失效、放弃草稿）时换 key；同账号重登保留草稿。 */}
                    {ready && view === "flow" && (
                        <Suspense fallback={<p className="placeholder">正在加载流程页…</p>}>
                            <FlowView
                                runs={run?.stations}
                                key={editEpoch}
                                station={flowStation}
                                recordId={me.role !== "viewer" ? flowRecord : undefined}
                                onStation={(id) => {
                                    setFlowRecord(undefined);
                                    setFlowStation(id);
                                }}
                                reloadKey={configChanges}
                                stationFileKey={stationFileChanges}
                                welcomeCount={welcomes}
                                locks={locks}
                                runState={runConfirmed ? (run?.state ?? null) : null}
                                canEdit={me.role !== "viewer"}
                                isAdmin={me.role === "admin"}
                                authPaused={authPaused}
                                onRelogin={() => setLoginOpen(true)}
                                onDirtyChange={handleDirtyChange}
                                registryKey={registryChanges}
                                onOpenScript={(name) => goTo({ view: "models", script: name })}
                            />
                        </Suspense>
                    )}
                    {ready && view === "records" && (
                        <RecordsView
                            key={token ?? ""}
                            onTry={
                                me.role === "viewer"
                                    ? undefined
                                    : (record) => {
                                          setFlowStation(record.station);
                                          setFlowRecord(record.id);
                                          setView("flow");
                                      }
                            }
                        />
                    )}
                    {ready && view === "models" && (
                        <ModelsPage
                            key={editEpoch}
                            script={script ?? null}
                            canEdit={me.role !== "viewer"}
                            isAdmin={me.role === "admin"}
                            onDirtyChange={handleDirtyChange}
                            runState={runConfirmed ? (run?.state ?? null) : null}
                        />
                    )}
                    {ready && view === "integration" && (
                        <IntegrationView
                            key={editEpoch}
                            isAdmin={me.role === "admin"}
                            local={local}
                            stations={run?.stations ?? null}
                            authPaused={authPaused}
                            reloadKey={integrationKey}
                            onDirtyChange={handleDirtyChange}
                        />
                    )}
                    {ready && view === "accounts" && (
                        <AccountsView key={token ?? ""} me={me} reloadKey={welcomes} />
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
                    message={authPaused ? SESSION_LOST_DRAFT : undefined}
                    onDone={
                        authPaused
                            ? undefined
                            : () => {
                                  setLoginOpen(false);
                                  setNotice(null);
                                  setEditEpoch((n) => n + 1);
                              }
                    }
                    onAuthenticate={
                        authHold !== null
                            ? (result) => {
                                  setLoginOpen(false);
                                  if (result.user === authHold.user) {
                                      authHoldRef.current = null;
                                      setAuthHold(null);
                                      setNotice(null);
                                      setMe((prev) =>
                                          prev === null
                                              ? prev
                                              : {
                                                    ...prev,
                                                    user: result.user,
                                                    role: result.role,
                                                    expires_at: result.expires_at,
                                                },
                                      );
                                      setToken(result.token);
                                  } else {
                                      setLeave({ switchLogin: result });
                                  }
                              }
                            : undefined
                    }
                    onCancel={() => {
                        setLoginOpen(false);
                        if (authHold !== null) setLeave({ cancelRelogin: true });
                    }}
                />
            )}
            {leave !== null && leaveDialog !== null && (
                <ConfirmDialog
                    title={leaveDialog.title}
                    message={leaveDialog.message}
                    confirmText="丢掉改动"
                    onConfirm={() => {
                        setLeave(null);
                        if ("logout" in leave) {
                            void logout();
                        } else if ("view" in leave) {
                            if (authHoldRef.current !== null) discardHeldAuth(leave.view);
                            else setPlace(leave);
                        } else if ("switchLogin" in leave) {
                            const next = leave.switchLogin;
                            authHoldRef.current = null;
                            dirtyRef.current = false;
                            setAuthHold(null);
                            setDirty(false);
                            setEditEpoch((n) => n + 1);
                            setNotice(null);
                            setMe((prev) =>
                                prev === null
                                    ? prev
                                    : {
                                          ...prev,
                                          user: next.user,
                                          role: next.role,
                                          expires_at: next.expires_at,
                                      },
                            );
                            setToken(next.token);
                        } else {
                            discardHeldAuth();
                        }
                    }}
                    onCancel={() => {
                        if ("switchLogin" in leave) void api.revokeToken(leave.switchLogin.token);
                        setLeave(null);
                    }}
                />
            )}
        </div>
    );
}
