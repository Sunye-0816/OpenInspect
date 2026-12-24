// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 账号（接口文档第 2 节、3.26）：角色能做什么，名字和密码存之前的检查（和服务的一样）。

import type { Role } from "./api/types";

export const ROLES: readonly Role[] = ["viewer", "engineer", "admin"];

export const ROLE_NOTE: Record<Role, string> = {
    viewer: "只能看运行画面、记录和设置",
    engineer: "还能开始、停止运行，改流程和模型，训练",
    admin: "还能管账号，改对接设置和显卡加速，解开别人的锁",
};

const MAX_NAME_CHARS = 32;
const MIN_PASSWORD_CHARS = 8;
const MAX_PASSWORD_BYTES = 128;

// 名字哪里不对，能用时为 null。names 是已经有的。
export function userNameProblem(name: string, names: readonly string[]): string | null {
    if (name === "") return "还没填名字";
    if (/[\s\p{Cc}]/u.test(name)) return "名字里不能有空格";
    if ([...name].length > MAX_NAME_CHARS) return `名字最多 ${MAX_NAME_CHARS} 个字`;
    if (names.includes(name)) return "已经有这个名字";
    return null;
}

// 新密码哪里不对，again 是再输的一遍。能用时为 null。
export function newPasswordProblem(password: string, again: string): string | null {
    if ([...password].length < MIN_PASSWORD_CHARS) return `密码至少 ${MIN_PASSWORD_CHARS} 个字符`;
    if (new TextEncoder().encode(password).length > MAX_PASSWORD_BYTES)
        return `密码太长，最多 ${MAX_PASSWORD_BYTES} 个英文字符，中文大约 ${Math.floor(MAX_PASSWORD_BYTES / 3)} 个字`;
    if (password !== again) return "两遍输的密码不一样";
    return null;
}
