// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页的外壳：模型库、字模库每台电脑都有；装了训练环境的电脑上，工程师另有数据集、训练、权重和转换，最上面
// 是正在跑的任务；安装时勾了“NVIDIA 显卡推理”的，工程师另有显卡加速。别的工控机上只看得到这两个库。

import { type ReactNode, useEffect, useState } from "react";
import { api } from "../api/client";
import { useAcceleration } from "../accelerationState";
import type { RunStateName, TrainingEnvironment } from "../api/types";
import { environmentNote } from "../training";
import { jobPhase, useLatestJob } from "../trainingJob";
import { AccelerationView } from "./AccelerationView";
import { DatasetsView } from "./DatasetsView";
import { EnvironmentView } from "./EnvironmentView";
import { FontsView } from "./FontsView";
import { ModelsView } from "./ModelsView";
import { SetupDialog } from "./SetupDialog";
import { TrainView } from "./TrainView";
import { TrainingBar } from "./TrainingBar";
import { WeightsView } from "./WeightsView";

type Tab = "library" | "fonts" | "datasets" | "train" | "weights" | "environment" | "acceleration";

const TRAINING_TABS: { id: Tab; text: string }[] = [
    { id: "datasets", text: "数据集" },
    { id: "train", text: "训练" },
    { id: "weights", text: "权重和转换" },
    { id: "environment", text: "训练环境" },
];

interface Props {
    canEdit: boolean;
    isAdmin: boolean;
    runState: RunStateName | null; // 检测的运行状态；null：还不知道
}

export function ModelsPage({ canEdit, isAdmin, runState }: Props) {
    const latest = useLatestJob();
    const phase = jobPhase(latest);
    const [env, setEnv] = useState<TrainingEnvironment | null>(null);
    const [tab, setTab] = useState<Tab>("library");
    const [selected, setSelected] = useState<string | null>(null);
    const [settingUp, setSettingUp] = useState(false);
    const [removals, setRemovals] = useState(0); // 删掉过几次训练环境，变了就重新读

    useEffect(() => {
        let cancelled = false;
        // 读不到就当没有训练的部分，模型库照样用。
        api.training().then(
            (e) => {
                if (!cancelled) setEnv(e);
            },
            () => undefined,
        );
        return () => {
            cancelled = true;
        };
    }, [phase, removals]);

    const note = environmentNote(env);
    const training =
        canEdit && env !== null && env.state !== "unavailable" && env.state !== "not_installed";
    const { acceleration } = useAcceleration();
    const gpu = canEdit && acceleration !== null && acceleration.state !== "unavailable";
    const tabs: { id: Tab; text: string }[] = [
        { id: "library", text: "模型库" },
        { id: "fonts", text: "字模库" },
        ...(training ? TRAINING_TABS : []),
        ...(gpu ? [{ id: "acceleration", text: "显卡加速" } as const] : []),
    ];
    const shown: Tab = tabs.some((t) => t.id === tab) ? tab : "library";
    const busy = latest.job?.state === "running";
    const blocked = note?.text ?? (busy ? "有任务在跑，做完再开始" : null);
    const openModel = (name: string) => {
        setTab("library");
        setSelected(name);
    };
    const views: Record<Tab, () => ReactNode> = {
        library: () => (
            <ModelsView
                canEdit={canEdit}
                canAnnotate={training}
                selected={selected}
                onSelect={setSelected}
            />
        ),
        fonts: () => <FontsView canEdit={canEdit} />,
        datasets: () => <DatasetsView phase={phase} blocked={blocked} runState={runState} />,
        train: () =>
            env !== null && (
                <TrainView
                    env={env}
                    latest={latest}
                    runState={runState}
                    phase={phase}
                    blocked={blocked}
                    onOpenModel={openModel}
                />
            ),
        weights: () => <WeightsView phase={phase} blocked={blocked} />,
        environment: () =>
            env !== null && (
                <EnvironmentView
                    env={env}
                    isAdmin={isAdmin}
                    busy={busy}
                    onSetup={() => setSettingUp(true)}
                    onRemoved={() => setRemovals((n) => n + 1)}
                />
            ),
        acceleration: () => (
            <AccelerationView isAdmin={isAdmin} runState={runState} trainingBusy={busy} />
        ),
    };
    return (
        <div className="models-page">
            <TrainingBar latest={latest} canEdit={canEdit} onOpenModel={openModel} />
            {canEdit && note !== null && !(busy && latest.job?.kind === "install") && (
                <div className="training-note" data-testid="training-note">
                    <span>{note.text}</span>
                    {note.action !== null &&
                        (isAdmin ? (
                            <button
                                type="button"
                                disabled={busy}
                                onClick={() => setSettingUp(true)}
                            >
                                {note.action}
                            </button>
                        ) : (
                            <span>请管理员登录后在这里{note.action}。</span>
                        ))}
                </div>
            )}
            {settingUp && env !== null && (
                <SetupDialog
                    env={env}
                    title={note?.action ?? "重新安装训练环境"}
                    onDone={() => setSettingUp(false)}
                    onCancel={() => setSettingUp(false)}
                />
            )}
            <div className="model-tabs" role="tablist" aria-label="模型页的内容">
                {tabs.map((t) => (
                    <button
                        key={t.id}
                        type="button"
                        role="tab"
                        aria-selected={t.id === shown}
                        onClick={() => setTab(t.id)}
                    >
                        {t.text}
                    </button>
                ))}
            </div>
            {views[shown]()}
        </div>
    );
}
