// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “显卡加速”：显卡和运行库的情况，管理员在这里装运行库、打开、关掉、删除；下面是显卡检查，通过了才能打开。

import { useState } from "react";
import { refreshAcceleration, updateAcceleration, useAcceleration } from "../accelerationState";
import { stateNote } from "../acceleration";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { RunStateName } from "../api/types";
import { sizeText } from "../models";
import { timeText } from "../text";
import "../acceleration.css";
import { ConfirmDialog } from "./ConfirmDialog";
import { GpuCheckView } from "./GpuCheckView";
import { RuntimeDialog } from "./RuntimeDialog";

interface Props {
    isAdmin: boolean;
    runState: RunStateName | null; // null：还不知道
    trainingBusy: boolean; // 有训练任务在跑
}

export function AccelerationView({ isAdmin, runState, trainingBusy }: Props) {
    const { acceleration: a, check } = useAcceleration();
    const [installing, setInstalling] = useState(false);
    const [confirming, setConfirming] = useState(false);
    const [busy, setBusy] = useState(false);
    const [error, setError] = useState<string | null>(null);
    if (a === null) return null;

    const checking = check?.state === "running";
    // 现在不能改、不能检查的原因。
    const blocked =
        runState !== "stopped"
            ? "正在运行，停止以后才能改、才能检查。"
            : checking
              ? "正在做显卡检查，做完或者取消以后才能改。"
              : null;

    async function act(action: () => Promise<void>) {
        setBusy(true);
        setError(null);
        try {
            await action();
        } catch (e) {
            setError(e instanceof ApiError ? describeError(e) : "操作没成功");
            refreshAcceleration();
        } finally {
            setBusy(false);
        }
    }
    const turn = (on: boolean) =>
        act(async () => updateAcceleration(await api.setAcceleration(on)));
    const remove = () =>
        act(async () => {
            await api.removeRuntime();
            refreshAcceleration();
        });

    const note = stateNote(a);
    const installed = a.runtime !== null;
    const needsInstall =
        !installed || a.state === "outdated" || a.state === "broken" || a.state === "not_installed";
    const locked = blocked !== null || busy;
    return (
        <div className="acceleration-view">
            <section aria-label="显卡加速">
                <p className={`acceleration-note ${note.level}`} data-testid="acceleration-note">
                    {note.text}
                </p>
                <dl className="facts">
                    <dt>显卡</dt>
                    <dd>{a.gpu === null ? "没有找到" : `${a.gpu.name}（驱动 ${a.gpu.driver}）`}</dd>
                    <dt>运行库</dt>
                    <dd>
                        {a.runtime === null
                            ? "没装"
                            : `TensorRT for RTX ${a.runtime.version}，` +
                              `${a.runtime.installed_by} 在 ${timeText(a.runtime.installed_at)} 装的`}
                    </dd>
                    <dt>准备好的模型</dt>
                    <dd>{a.cache_bytes === 0 ? "还没有" : `占 ${sizeText(a.cache_bytes)}`}</dd>
                </dl>
                {error !== null && (
                    <p className="error" role="alert">
                        {error}
                    </p>
                )}
                {isAdmin ? (
                    <div className="actions">
                        {(a.state === "off" || a.state === "on") && (
                            <button
                                type="button"
                                className={a.state === "off" ? "primary" : undefined}
                                disabled={locked || (a.state === "off" && a.check_needed)}
                                onClick={() => void turn(a.state === "off")}
                            >
                                {a.state === "off" ? "打开显卡加速" : "关掉显卡加速"}
                            </button>
                        )}
                        {needsInstall && (
                            <button
                                type="button"
                                className="primary"
                                disabled={locked}
                                onClick={() => setInstalling(true)}
                            >
                                {installed ? "重新装运行库" : "装运行库"}
                            </button>
                        )}
                        {installed && (
                            <button
                                type="button"
                                className="danger"
                                disabled={locked}
                                onClick={() => setConfirming(true)}
                            >
                                删除运行库
                            </button>
                        )}
                    </div>
                ) : (
                    <p className="param-note">装运行库、打开、关掉要管理员登录。</p>
                )}
                {blocked !== null && <p className="param-note">{blocked}</p>}
            </section>
            <GpuCheckView
                check={check}
                blocked={
                    runState !== "stopped"
                        ? blocked
                        : trainingBusy
                          ? "有训练任务在跑，等它做完再检查。"
                          : null
                }
            />
            {installing && a.package !== null && (
                <RuntimeDialog acceleration={a} onClose={() => setInstalling(false)} />
            )}
            {confirming && (
                <ConfirmDialog
                    title="删除运行库？"
                    message="显卡加速会关掉，模型改回在 CPU 上跑。准备好的模型也一起删，以后要用得重新装、重新检查。"
                    confirmText="删除"
                    onCancel={() => setConfirming(false)}
                    onConfirm={() => {
                        setConfirming(false);
                        void remove();
                    }}
                />
            )}
        </div>
    );
}
