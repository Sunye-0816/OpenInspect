// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 改流程用的锁（接口文档 3.7）：点“编辑”先锁定，每 30 秒续期，点“完成”解锁，离开流程页时也解锁
// （用这个钩子的组件按工位和流程文件加 key，换工位就是换一个组件）。
// 锁丢了（过期、被管理员解开、别人锁上了）时变成只读，界面上没保存的改动留着，重新锁上还能接着改。
// 锁丢没丢看 WebSocket 推来的 lock 消息和续期的结果：服务在过期后的续期里会直接给一把新锁，所以续期拿到的
// 不是原来那把也算丢过（期间别人可能改过文件）。

import { useCallback, useEffect, useLayoutEffect, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { LockInfo } from "../api/types";
import { lockHolderText, sameLock } from "./locks";

export const RENEW_INTERVAL_MS = 30_000;

export type EditLock =
    | { state: "off" }
    | { state: "acquiring" }
    | { state: "held"; lock: LockInfo }
    | { state: "lost"; reason: string };

const RELEASED = "锁已经解开了（过期了，或者被管理员解开了），现在只能看。";
const AUTH_LOST = "登录失效过，原来的锁已经解开了，现在只能看。";

function lockOfError(e: unknown): LockInfo | null {
    if (!(e instanceof ApiError) || e.reason !== "locked") return null;
    const body = e.body;
    if (typeof body !== "object" || body === null) return null;
    const lock = (body as { lock?: unknown }).lock;
    return typeof lock === "object" && lock !== null ? (lock as LockInfo) : null;
}

function failureText(e: unknown): string {
    const holder = lockOfError(e);
    if (holder !== null) return `${lockHolderText(holder)}，等改完再锁。`;
    return `锁定失败：${e instanceof ApiError ? describeError(e) : String(e)}`;
}

// station：要改的工位；current：WebSocket 上这个工位的流程文件现在的锁；
// suspended：工位文件刚变正在核对或工位已改绑到别的流程文件，暂停续期、停止自动解锁，防止误解别人的锁；
// authPaused：登录已失效且暂存草稿，原锁随旧令牌消失，按丢锁转为只读并停止续期和解锁。
export function useFlowLock(
    station: string,
    current: LockInfo | null,
    suspended = false,
    authPaused = false,
) {
    const [edit, setEdit] = useState<EditLock>({ state: "off" });
    const [error, setError] = useState<string | null>(null);
    const paused = suspended || authPaused;
    const held = edit.state === "held" ? edit.lock : null;
    const heldRef = useRef<LockInfo | null>(null);
    heldRef.current = held;
    const pausedRef = useRef(paused);
    pausedRef.current = paused;
    const authPausedRef = useRef(authPaused);
    authPausedRef.current = authPaused;
    // 接口 3.7 的管理员 DELETE 能强制解锁。只在仍持有原锁且未改绑/未暂停时自动释放，丢锁或改绑后不能再发。
    const canRelease = useRef(false);
    canRelease.current = !paused && held !== null && (current === null || sameLock(current, held));

    useLayoutEffect(() => {
        if (!authPaused) return;
        setEdit((prev) =>
            prev.state === "held" || prev.state === "acquiring"
                ? { state: "lost", reason: AUTH_LOST }
                : prev,
        );
        setError(null);
    }, [authPaused]);

    // 锁上了返回 true。
    const start = useCallback(async (): Promise<boolean> => {
        if (pausedRef.current) return false;
        const before = edit;
        setEdit({ state: "acquiring" });
        setError(null);
        try {
            const { lock } = await api.lockFlow(station);
            if (pausedRef.current) return false;
            setEdit({ state: "held", lock });
            return true;
        } catch (e) {
            if (pausedRef.current) return false;
            setError(failureText(e));
            // 锁丢了以后重新锁不上：还是只读，改动留着。
            setEdit(before.state === "lost" ? before : { state: "off" });
            return false;
        }
    }, [station, edit]);

    const finish = useCallback(async () => {
        const release = canRelease.current;
        canRelease.current = false;
        setEdit({ state: "off" });
        setError(null);
        if (release) await api.unlockFlow(station).catch(() => undefined);
    }, [station]);

    // 续期。拿到的不是原来那把锁，或者别人锁着，都算锁丢了；连不上时等下一次再续。暂停或改绑后立即停止。
    useEffect(() => {
        if (held === null || paused) return;
        const timer = setInterval(() => {
            if (pausedRef.current) return;
            api.lockFlow(station).then(
                ({ lock }) => {
                    if (pausedRef.current) return;
                    if (sameLock(lock, heldRef.current)) setEdit({ state: "held", lock });
                    else if (heldRef.current !== null) setEdit({ state: "lost", reason: RELEASED });
                },
                (e: unknown) => {
                    if (pausedRef.current) return;
                    const holder = lockOfError(e);
                    if (holder !== null && heldRef.current !== null) {
                        setEdit({
                            state: "lost",
                            reason: `${lockHolderText(holder)}，现在只能看。`,
                        });
                    }
                },
            );
        }, RENEW_INTERVAL_MS);
        return () => clearInterval(timer);
    }, [held, station, paused]);

    // WebSocket 推来的锁变了：自己的锁没了（解开、过期），或者换成了别人的。
    // 登录暂停期间由上面的 layout effect 统一写成 AUTH_LOST，这里不再用旧的 heldRef 盖掉原因。
    const previous = useRef<LockInfo | null>(current);
    useEffect(() => {
        const before = previous.current;
        previous.current = current;
        const mine = heldRef.current;
        if (mine === null || authPausedRef.current) return;
        if (current !== null && !sameLock(current, mine)) {
            setEdit({ state: "lost", reason: `${lockHolderText(current)}，现在只能看。` });
        } else if (current === null && sameLock(before, mine)) {
            setEdit({ state: "lost", reason: RELEASED });
        }
    }, [current]);

    // 离开流程页、换工位时解开自己的锁。
    useEffect(() => {
        return () => {
            if (canRelease.current) api.unlockFlow(station).catch(() => undefined);
        };
    }, [station]);

    return { edit, error, start, finish };
}
