// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “账号”页的对话框：加账号、改角色、重设别人的密码、改自己的密码。做成了调 onDone，没成的原因留在对话框里。

import { type FormEvent, type ReactNode, useState } from "react";
import { newPasswordProblem, ROLE_NOTE, ROLES, userNameProblem } from "../accounts";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { Role, UserInfo } from "../api/types";
import { ROLE_TEXT } from "../text";
import { ModalDialog } from "./ModalDialog";

interface DialogProps {
    onDone(message: string): void;
    onFailed(): void; // 没成：名单可能不是最新的
    onCancel(): void;
}

interface FormProps extends DialogProps {
    title: string;
    submitText: string;
    disabled?: boolean;
    // 填得不对时返回原因，不发请求。
    check?(): string | null;
    // 发请求，返回做成以后说的话。
    save(): Promise<string>;
    children: ReactNode;
}

function AccountForm(props: FormProps) {
    const { title, submitText, disabled = false, check, save, children } = props;
    const { onDone, onFailed, onCancel } = props;
    const [busy, setBusy] = useState(false);
    const [error, setError] = useState<string | null>(null);

    async function submit(event: FormEvent) {
        event.preventDefault();
        const problem = check?.() ?? null;
        setError(problem);
        if (problem !== null) return;
        setBusy(true);
        try {
            onDone(await save());
        } catch (e) {
            setError(e instanceof ApiError ? describeError(e) : String(e));
            setBusy(false);
            onFailed();
        }
    }

    // 正在存的时候不能取消：存没存成还不知道。
    return (
        <ModalDialog title={title} className="account-dialog" onCancel={busy ? () => {} : onCancel}>
            <form onSubmit={(e) => void submit(e)}>
                {children}
                {error !== null && (
                    <p className="error" role="alert">
                        {error}
                    </p>
                )}
                <div className="actions">
                    <button type="button" disabled={busy} onClick={onCancel}>
                        取消
                    </button>
                    <button type="submit" className="primary" disabled={busy || disabled}>
                        {busy ? "正在保存…" : submitText}
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}

function PasswordInput(props: {
    label: string;
    value: string;
    current?: boolean; // 现在的密码，不是新的
    onChange(value: string): void;
}) {
    return (
        <label>
            {props.label}
            <input
                type="password"
                autoComplete={props.current === true ? "current-password" : "new-password"}
                value={props.value}
                onChange={(e) => props.onChange(e.target.value)}
            />
        </label>
    );
}

function RoleChoice({ role, onChange }: { role: Role; onChange(role: Role): void }) {
    return (
        <fieldset className="role-choice">
            <legend>角色</legend>
            {ROLES.map((r) => (
                <label key={r}>
                    <input
                        type="radio"
                        name="role"
                        checked={role === r}
                        onChange={() => onChange(r)}
                    />
                    <span>
                        {ROLE_TEXT[r]}
                        <span className="account-note">{ROLE_NOTE[r]}</span>
                    </span>
                </label>
            ))}
        </fieldset>
    );
}

export function AddUserDialog({ users, ...rest }: DialogProps & { users: readonly UserInfo[] }) {
    const [typed, setTyped] = useState("");
    const [role, setRole] = useState<Role>("viewer");
    const [password, setPassword] = useState("");
    const [again, setAgain] = useState("");
    const name = typed.trim(); // 登录时也去掉两头的空格
    return (
        <AccountForm
            {...rest}
            title="加账号"
            submitText="加上"
            check={() =>
                userNameProblem(
                    name,
                    users.map((u) => u.name),
                ) ?? newPasswordProblem(password, again)
            }
            save={async () => {
                await api.addUser(name, role, password);
                return `已加上 ${name}（${ROLE_TEXT[role]}）`;
            }}
        >
            <label>
                名字
                <input
                    type="text"
                    autoComplete="off"
                    spellCheck={false}
                    autoFocus
                    value={typed}
                    onChange={(e) => setTyped(e.target.value)}
                />
            </label>
            <RoleChoice role={role} onChange={setRole} />
            <PasswordInput label="密码（至少 8 个字符）" value={password} onChange={setPassword} />
            <PasswordInput label="再输一遍" value={again} onChange={setAgain} />
        </AccountForm>
    );
}

export function RoleDialog({ user, ...rest }: DialogProps & { user: UserInfo }) {
    const [role, setRole] = useState<Role>(user.role);
    return (
        <AccountForm
            {...rest}
            title={`改 ${user.name} 的角色`}
            submitText="保存"
            disabled={role === user.role}
            save={async () => {
                await api.setUserRole(user.name, role);
                return `${user.name} 现在是${ROLE_TEXT[role]}`;
            }}
        >
            <RoleChoice role={role} onChange={setRole} />
            <p className="account-note">保存后 {user.name} 要重新登录。</p>
        </AccountForm>
    );
}

export function ResetPasswordDialog({ user, ...rest }: DialogProps & { user: UserInfo }) {
    const [password, setPassword] = useState("");
    const [again, setAgain] = useState("");
    return (
        <AccountForm
            {...rest}
            title={`重设 ${user.name} 的密码`}
            submitText="保存"
            check={() => newPasswordProblem(password, again)}
            save={async () => {
                await api.setUserPassword(user.name, password);
                return `${user.name} 的密码改好了，要用新密码重新登录`;
            }}
        >
            <PasswordInput
                label="新密码（至少 8 个字符）"
                value={password}
                onChange={setPassword}
            />
            <PasswordInput label="再输一遍" value={again} onChange={setAgain} />
            <p className="account-note">
                保存后用这个账号的人要重新登录。PLC 用这个账号连 OPC UA 的，也要在 PLC
                上换成新密码。
            </p>
        </AccountForm>
    );
}

export function OwnPasswordDialog(props: DialogProps) {
    const [old, setOld] = useState("");
    const [password, setPassword] = useState("");
    const [again, setAgain] = useState("");
    return (
        <AccountForm
            {...props}
            title="改我的密码"
            submitText="保存"
            check={() => (old === "" ? "还没填现在的密码" : newPasswordProblem(password, again))}
            save={async () => {
                await api.changePassword(old, password);
                return "密码改好了，下次用新密码登录";
            }}
        >
            <PasswordInput label="现在的密码" current value={old} onChange={setOld} />
            <PasswordInput
                label="新密码（至少 8 个字符）"
                value={password}
                onChange={setPassword}
            />
            <PasswordInput label="再输一遍" value={again} onChange={setAgain} />
            <p className="account-note">这里不用重新登录，在别的电脑上登录着的要重新登录。</p>
        </AccountForm>
    );
}
