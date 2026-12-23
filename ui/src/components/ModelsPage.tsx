// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页的外壳：模型库每台电脑都有，最上面是正在跑的训练任务；没装训练环境的电脑上只有一句说明。

import { useEffect, useState } from "react";
import { api } from "../api/client";
import type { TrainingEnvironment } from "../api/types";
import { jobPhase, useLatestJob } from "../trainingJob";
import { ModelsView } from "./ModelsView";
import { TrainingBar } from "./TrainingBar";

// 训练环境现在为什么不能用，能用时为 null。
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

export function ModelsPage({ canEdit }: { canEdit: boolean }) {
    const latest = useLatestJob();
    const phase = jobPhase(latest);
    const [env, setEnv] = useState<TrainingEnvironment | null>(null);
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
    return (
        <div className="models-page">
            <TrainingBar latest={latest} canEdit={canEdit} onOpenModel={setSelected} />
            {canEdit && note !== null && (
                <p className="training-note" data-testid="training-note">
                    {note}
                </p>
            )}
            <ModelsView canEdit={canEdit} selected={selected} onSelect={setSelected} />
        </div>
    );
}
