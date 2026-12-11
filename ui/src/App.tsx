// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 页面框架：先读服务信息和当前身份；别的电脑来的先登录；能看了以后连 WebSocket，按推送更新运行状态。

import { useCallback, useEffect, useState, useSyncExternalStore } from "react";
import { api, getToken, onTokenRejected, setToken, subscribeToken } from "./api/client";
import { ApiError, describeError } from "./api/errors";
import type { Me, RunState, ServiceInfo } from "./api/types";
import { InfoView } from "./components/InfoView";
import { LoginDialog, LoginPage } from "./components/LoginForm";
import { RunView } from "./components/RunView";
import { TopBar, type View } from "./components/TopBar";
import { type ConnectionStatus, LiveClient } from "./live/liveClient";
import type { ServerMessage } from "./live/messages";
import { applyMessage } from "./live/runState";

// loading：正在读；login：别的电脑来的，要先登录；ready：能看了；offline：连不上服务，过一会儿再试。
type Phase = "loading" | "login" | "ready" | "offline";

const RETRY_LOAD_MS = 3000;
const SESSION_LOST = "登录已失效（服务可能重启过），请重新登录";

export function App() {
    const token = useSyncExternalStore(subscribeToken, getToken);
    const [phase, setPhase] = useState<Phase>("loading");
    const [info, setInfo] = useState<ServiceInfo | null>(null);
    const [me, setMe] = useState<Me | null>(null);
    const [run, setRun] = useState<RunState | null>(null);
    const [connection, setConnection] = useState<ConnectionStatus | null>(null);
    const [view, setView] = useState<View>("run");
    const [loginOpen, setLoginOpen] = useState(false);
    const [notice, setNotice] = useState<string | null>(null);
    const [loads, setLoads] = useState(0); // 加一就重新读服务信息和身份

    const reload = useCallback(() => setLoads((n) => n + 1), []);

    // HTTP 请求的令牌被拒绝：client.ts 已经清掉令牌，下面的读取会按没登录重来。
    useEffect(() => onTokenRejected((e) => setNotice(describeError(e))), []);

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

    const onMessage = useCallback((m: ServerMessage) => {
        setRun((r) => applyMessage(r, m));
        if (m.type === "run_state" || m.type === "config_changed") {
            // 工位可能变了（换了工位文件、开始了新的一次运行），以服务为准再读一次。
            api.run().then(setRun, () => undefined);
        }
        if (m.type === "config_changed" && m.what === "station_file") {
            api.info().then(setInfo, () => undefined);
        }
    }, []);

    // 能看了就连 WebSocket；令牌变了就用新令牌重连。
    useEffect(() => {
        if (phase !== "ready") return;
        const client = new LiveClient({
            onStatus: (status) => {
                setConnection(status);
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
        });
        client.connect(token, { results: false, stats: true });
        return () => {
            client.close();
            setConnection(null);
        };
    }, [phase, token, onMessage, reload]);

    async function logout() {
        try {
            await api.logout();
        } catch {
            // 连不上服务时令牌也已经在本地清掉了。
        }
    }

    const ready = phase === "ready" && info !== null && me !== null;
    return (
        <div className="app">
            <TopBar
                info={info}
                me={ready ? me : null}
                run={ready ? run : null}
                connection={ready ? connection : null}
                view={ready ? view : null}
                onView={setView}
                onLogin={() => setLoginOpen(true)}
                onLogout={() => void logout()}
            />
            {notice !== null && (
                <div className="notice" role="status" data-testid="notice">
                    <span>{notice}</span>
                    <button type="button" onClick={() => setNotice(null)}>
                        知道了
                    </button>
                </div>
            )}
            <main>
                {phase === "loading" && <p className="placeholder">正在连接检测服务…</p>}
                {phase === "offline" && <p className="error">连不上检测服务，过几秒自动再试。</p>}
                {phase === "login" && <LoginPage onDone={() => setNotice(null)} />}
                {ready &&
                    (view === "run" ? (
                        <RunView run={run} />
                    ) : (
                        // 令牌变了（登录、退出、被拒绝）就重新读注册表。
                        <InfoView key={token ?? ""} info={info} />
                    ))}
            </main>
            {loginOpen && ready && (
                <LoginDialog
                    onDone={() => {
                        setLoginOpen(false);
                        setNotice(null);
                    }}
                    onCancel={() => setLoginOpen(false)}
                />
            )}
        </div>
    );
}
