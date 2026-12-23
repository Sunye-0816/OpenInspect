// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页的外壳：模型库每台电脑都有；装了训练环境的电脑上，工程师另有数据集、训练、权重和转换，最上面是正在跑的
// 任务。工控机上只看得到模型库。

import { type ReactNode, useEffect, useState } from "react";
import { api } from "../api/client";
import type { RunStateName, TrainingEnvironment } from "../api/types";
import { jobPhase, useLatestJob } from "../trainingJob";
import { DatasetsView } from "./DatasetsView";
import { ModelsView } from "./ModelsView";
import { TrainView } from "./TrainView";
import { TrainingBar } from "./TrainingBar";
import { WeightsView } from "./WeightsView";

type Tab = "library" | "datasets" | "train" | "weights";

const TABS: { id: Tab; text: string }[] = [
    { id: "library", text: "模型库" },
    { id: "datasets", text: "数据集" },
    { id: "train", text: "训练" },
    { id: "weights", text: "权重和转换" },
];

// 训练环境现在能不能用，能用时为 null。
function environmentNote(env: TrainingEnvironment | null): string | null {
    switch (env?.state) {
        case "unavailable":
            return "训练和转换请到装了训练环境的电脑上做。";
        case "not_installed":
            return "这台电脑还没装训练环境，现在只能管理模型。";
        case "outdated":
            return "软件升级过，训练环境要更新才能用。";
        case "broken":
            return `训练环境用不了，要重新安装（${env.error?.message ?? "原因不明"}）。`;
        default:
            return null;
    }
}

interface Props {
    canEdit: boolean;
    runState: RunStateName | null; // 检测的运行状态；null：还不知道
}

export function ModelsPage({ canEdit, runState }: Props) {
    const latest = useLatestJob();
    const phase = jobPhase(latest);
    const [env, setEnv] = useState<TrainingEnvironment | null>(null);
    const [tab, setTab] = useState<Tab>("library");
    const [selected, setSelected] = useState<string | null>(null);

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
    }, [phase]);

    const note = environmentNote(env);
    const training =
        canEdit && env !== null && env.state !== "unavailable" && env.state !== "not_installed";
    const shown: Tab = training ? tab : "library";
    const blocked = note ?? (latest.job?.state === "running" ? "有任务在跑，做完再开始" : null);
    const openModel = (name: string) => {
        setTab("library");
        setSelected(name);
    };
    const views: Record<Tab, () => ReactNode> = {
        library: () => <ModelsView canEdit={canEdit} selected={selected} onSelect={setSelected} />,
        datasets: () => <DatasetsView phase={phase} blocked={blocked} />,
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
    };
    return (
        <div className="models-page">
            <TrainingBar latest={latest} canEdit={canEdit} onOpenModel={openModel} />
            {canEdit && note !== null && (
                <p className="training-note" data-testid="training-note">
                    {note}
                </p>
            )}
            {training && (
                <div className="model-tabs" role="tablist" aria-label="模型页的内容">
                    {TABS.map((t) => (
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
            )}
            {views[shown]()}
        </div>
    );
}
