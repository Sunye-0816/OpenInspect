// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “账号”页（接口文档 3.26）：每个人改自己的密码，管理员加、改、删别人的账号。改了马上生效。
// 自己的角色不能改、自己的账号不能删，所以总剩一个管理员。

import { useCallback, useEffect, useRef, useState } from "react";
import "../accounts.css";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { Me, UserInfo } from "../api/types";
import { ROLE_TEXT } from "../text";
import {
    AddUserDialog,
    OwnPasswordDialog,
    ResetPasswordDialog,
    RoleDialog,
} from "./AccountDialogs";
import { ConfirmDialog } from "./ConfirmDialog";

interface Props {
    me: Me;
    reloadKey: number; // 重新连上服务就加一
}

type Dialog =
    { kind: "own" } | { kind: "add" } | { kind: "role" | "password" | "remove"; user: UserInfo };

const errorText = (e: unknown) => (e instanceof ApiError ? describeError(e) : String(e));

export function AccountsView({ me, reloadKey }: Props) {
    const isAdmin = me.role === "admin";
    const [users, setUsers] = useState<readonly UserInfo[] | null>(null);
    const [loadError, setLoadError] = useState<string | null>(null);
    const [dialog, setDialog] = useState<Dialog | null>(null);
    const [message, setMessage] = useState<{ text: string; failed: boolean } | null>(null);
    const version = useRef(0); // 只用最后一次读到的

    const reload = useCallback(() => {
        if (!isAdmin) return;
        const mine = ++version.current;
        api.users().then(
            (list) => {
                if (mine !== version.current) return;
                setUsers(list.users);
                setLoadError(null);
            },
            (e: unknown) => {
                if (mine === version.current) setLoadError(errorText(e));
            },
        );
    }, [isAdmin]);
    useEffect(reload, [reload, reloadKey]);
    useEffect(
        () => () => {
            ++version.current;
        },
        [],
    );

    const open = (next: Dialog) => {
        setMessage(null);
        setDialog(next);
    };
    const done = (text: string) => {
        setDialog(null);
        setMessage({ text, failed: false });
        reload();
    };
    async function remove(user: UserInfo) {
        setDialog(null);
        try {
            await api.deleteUser(user.name);
            done(`已删掉 ${user.name}`);
        } catch (e) {
            setMessage({ text: `没删掉 ${user.name}：${errorText(e)}`, failed: true });
            reload();
        }
    }

    if (me.user === null) {
        return (
            <section className="accounts-view" data-testid="accounts">
                <h2>账号</h2>
                <p>
                    现在没有登录。登录以后可以改自己的密码，管理员还能加账号、改别人的角色和密码。
                </p>
            </section>
        );
    }
    const dialogProps = { onDone: done, onFailed: reload, onCancel: () => setDialog(null) };
    return (
        <section className="accounts-view" data-testid="accounts">
            <h2>账号</h2>
            {message !== null && (
                <p
                    className={message.failed ? "error" : "account-done"}
                    role={message.failed ? "alert" : "status"}
                    data-testid="account-message"
                >
                    {message.text}
                </p>
            )}
            <div className="account-card">
                <h3>我的账号</h3>
                <p>
                    <span className="account-name">{me.user}</span> · {ROLE_TEXT[me.role]}
                </p>
                <button type="button" onClick={() => open({ kind: "own" })}>
                    改密码
                </button>
            </div>
            {isAdmin && (
                <div className="account-card">
                    <h3>全部账号</h3>
                    <button
                        type="button"
                        className="primary"
                        disabled={users === null}
                        onClick={() => open({ kind: "add" })}
                    >
                        加账号
                    </button>
                    {loadError !== null && (
                        <p className="error" role="alert">
                            读不了账号：{loadError}{" "}
                            <button type="button" onClick={reload}>
                                再读一次
                            </button>
                        </p>
                    )}
                    {users !== null && (
                        <table>
                            <thead>
                                <tr>
                                    <th>名字</th>
                                    <th>角色</th>
                                    <th>操作</th>
                                </tr>
                            </thead>
                            <tbody>
                                {users.map((user) => (
                                    <tr key={user.name} data-testid={`user-${user.name}`}>
                                        <td className="account-name">{user.name}</td>
                                        <td>{ROLE_TEXT[user.role]}</td>
                                        <td>
                                            {user.name === me.user ? (
                                                <span className="account-note">
                                                    这是你自己，别的管理员才能改
                                                </span>
                                            ) : (
                                                <div className="account-actions">
                                                    <button
                                                        type="button"
                                                        onClick={() => open({ kind: "role", user })}
                                                    >
                                                        改角色
                                                    </button>
                                                    <button
                                                        type="button"
                                                        onClick={() =>
                                                            open({ kind: "password", user })
                                                        }
                                                    >
                                                        重设密码
                                                    </button>
                                                    <button
                                                        type="button"
                                                        onClick={() =>
                                                            open({ kind: "remove", user })
                                                        }
                                                    >
                                                        删除
                                                    </button>
                                                </div>
                                            )}
                                        </td>
                                    </tr>
                                ))}
                            </tbody>
                        </table>
                    )}
                </div>
            )}
            {dialog?.kind === "own" && <OwnPasswordDialog {...dialogProps} />}
            {dialog?.kind === "add" && <AddUserDialog {...dialogProps} users={users ?? []} />}
            {dialog?.kind === "role" && <RoleDialog {...dialogProps} user={dialog.user} />}
            {dialog?.kind === "password" && (
                <ResetPasswordDialog {...dialogProps} user={dialog.user} />
            )}
            {dialog?.kind === "remove" && (
                <ConfirmDialog
                    title="删除账号"
                    message={`删掉 ${dialog.user.name}（${ROLE_TEXT[dialog.user.role]}）？正在用这个账号的页面和 PLC 会马上断开，不能再登录。`}
                    confirmText="删除"
                    onConfirm={() => void remove(dialog.user)}
                    onCancel={() => setDialog(null)}
                />
            )}
        </section>
    );
}
