// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 装好的训练环境：在哪、用什么显卡、各个包的版本。管理员能重装、删掉。

import { Fragment, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { TrainingEnvironment } from "../api/types";
import { sizeText } from "../models";
import { ConfirmDialog } from "./ConfirmDialog";

interface Props {
    env: TrainingEnvironment;
    isAdmin: boolean;
    busy: boolean; // 有任务在跑
    onSetup(): void;
    onRemoved(): void;
}

const VERSION_NAMES: Record<string, string> = {
    python: "Python",
    torch: "PyTorch",
    rfdetr: "RF-DETR",
    anomalib: "Anomalib",
};

export function EnvironmentView({ env, isAdmin, busy, onSetup, onRemoved }: Props) {
    const [confirming, setConfirming] = useState(false);
    const [removing, setRemoving] = useState(false);
    const [error, setError] = useState<string | null>(null);

    async function remove() {
        setConfirming(false);
        setRemoving(true);
        setError(null);
        try {
            await api.removeTraining();
            onRemoved();
        } catch (e) {
            setError(e instanceof ApiError ? describeError(e) : "操作没成功");
        } finally {
            setRemoving(false);
        }
    }

    const gpu = env.devices[0];
    return (
        <section className="environment-view" aria-label="训练环境">
            <dl className="facts">
                <dt>用什么训练</dt>
                <dd data-testid="training-device">
                    {gpu === undefined
                        ? "处理器（没有能用的显卡，慢很多）"
                        : `${gpu.name}${gpu.memory_bytes === null ? "" : `，显存 ${sizeText(gpu.memory_bytes)}`}`}
                </dd>
                <dt>装在哪</dt>
                <dd>
                    {env.dir}（这个盘还剩 {sizeText(env.free_bytes)}）
                </dd>
                {Object.entries(env.versions).map(([name, version]) => (
                    <Fragment key={name}>
                        <dt>{VERSION_NAMES[name] ?? name}</dt>
                        <dd>{version}</dd>
                    </Fragment>
                ))}
            </dl>
            {gpu === undefined && env.gpu_error !== null && (
                <p className="param-note">显卡用不上的原因：{env.gpu_error}</p>
            )}
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                </p>
            )}
            {isAdmin && (
                <div className="actions">
                    <button type="button" disabled={busy || removing} onClick={onSetup}>
                        重新安装
                    </button>
                    <button
                        type="button"
                        className="danger"
                        disabled={busy || removing}
                        onClick={() => setConfirming(true)}
                    >
                        {removing ? "正在删除" : "删除训练环境"}
                    </button>
                </div>
            )}
            {confirming && (
                <ConfirmDialog
                    title="删除训练环境？"
                    message="腾出几 GB 的地方，数据集、权重、模型和训练记录都留着。以后要训练得重新下载安装。"
                    confirmText="删除"
                    onCancel={() => setConfirming(false)}
                    onConfirm={() => void remove()}
                />
            )}
        </section>
    );
}
