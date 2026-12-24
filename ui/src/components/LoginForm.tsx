// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 登录表单。别的电脑来的要先登录，表单占整页（LoginPage）；本机可以不登录，点顶栏的“登录”弹出
// 对话框（LoginDialog）。

import { type FormEvent, useEffect, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { LoginResult } from "../api/types";

function loginErrorText(e: unknown): string {
    if (!(e instanceof ApiError)) return "登录出错";
    // 服务启动时没给账号文件：谁也登录不了。
    if (e.code === "FailedPrecondition" && e.reason === "")
        return "服务没有账号文件（启动时没加 --users），不能登录";
    return describeError(e);
}

interface FormProps {
    onDone?: () => void;
    onAuthenticate?: (result: LoginResult) => void;
    onCancel?: () => void;
}

function LoginForm({ onDone, onAuthenticate, onCancel }: FormProps) {
    const [user, setUser] = useState("");
    const [password, setPassword] = useState("");
    const [busy, setBusy] = useState(false);
    const [error, setError] = useState<string | null>(null);

    async function submit(event: FormEvent) {
        event.preventDefault();
        setBusy(true);
        setError(null);
        try {
            if (onAuthenticate !== undefined) {
                const result = await api.authenticate(user.trim(), password);
                setPassword("");
                onAuthenticate(result);
            } else {
                await api.login(user.trim(), password);
                setPassword("");
                onDone?.();
            }
        } catch (e) {
            setError(loginErrorText(e));
        } finally {
            setBusy(false);
        }
    }

    return (
        <form className="login-form" onSubmit={(e) => void submit(e)}>
            <label>
                用户名
                <input
                    name="user"
                    autoComplete="username"
                    value={user}
                    onChange={(e) => setUser(e.target.value)}
                    required
                    autoFocus
                />
            </label>
            <label>
                密码
                <input
                    name="password"
                    type="password"
                    autoComplete="current-password"
                    value={password}
                    onChange={(e) => setPassword(e.target.value)}
                    required
                />
            </label>
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                </p>
            )}
            <div className="actions">
                {onCancel !== undefined && (
                    <button type="button" onClick={onCancel}>
                        取消
                    </button>
                )}
                <button type="submit" className="primary" disabled={busy}>
                    {busy ? "正在登录…" : "登录"}
                </button>
            </div>
        </form>
    );
}

export function LoginPage({ onDone }: { onDone(): void }) {
    return (
        <section className="login-page">
            <h2>登录</h2>
            <p>从别的电脑打开界面要先登录。</p>
            <LoginForm onDone={onDone} />
        </section>
    );
}

export function LoginDialog({
    message,
    onDone,
    onAuthenticate,
    onCancel,
}: {
    message?: string;
    onDone?: () => void;
    onAuthenticate?: (result: LoginResult) => void;
    onCancel(): void;
}) {
    const dialog = useRef<HTMLDialogElement>(null);
    useEffect(() => {
        const d = dialog.current;
        if (d !== null && !d.open) d.showModal();
    }, []);
    return (
        <dialog
            ref={dialog}
            className="login-dialog"
            aria-label="登录"
            onCancel={(e) => {
                e.preventDefault();
                onCancel();
            }}
        >
            <h2>登录</h2>
            {message !== undefined && <p className="login-note">{message}</p>}
            <LoginForm onDone={onDone} onAuthenticate={onAuthenticate} onCancel={onCancel} />
        </dialog>
    );
}
