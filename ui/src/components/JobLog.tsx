// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练任务日志的最后几行，还在跑时一直更新。

import { useCallback } from "react";
import { api } from "../api/client";
import type { TrainingJob } from "../api/types";
import { LogText } from "./LogText";

export function JobLog({ job, lines }: { job: TrainingJob; lines: number }) {
    const read = useCallback(() => api.trainingJobLog(job.id, lines), [job.id, lines]);
    return <LogText read={read} live={job.state === "running"} />;
}
