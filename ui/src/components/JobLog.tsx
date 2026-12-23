// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练任务日志的最后几行。还在跑时每 2 秒读一次，停在最下面。

import { useEffect, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { TrainingJob } from "../api/types";

const REFRESH_MS = 2000;

export function JobLog({ job, lines }: { job: TrainingJob; lines: number }) {
    const [text, setText] = useState("正在读日志…");
    const box = useRef<HTMLPreElement>(null);
    const running = job.state === "running";
    useEffect(() => {
        let cancelled = false;
        const read = () =>
            api.trainingJobLog(job.id, lines).then(
                (log) => {
                    if (!cancelled) setText(log.lines.join("\n") || "日志是空的");
                },
                (e: unknown) => {
                    if (!cancelled)
                        setText(e instanceof ApiError ? describeError(e) : "读不了日志");
                },
            );
        void read();
        const timer = running ? setInterval(() => void read(), REFRESH_MS) : undefined;
        return () => {
            cancelled = true;
            clearInterval(timer);
        };
    }, [job.id, running, lines]);
    useEffect(() => {
        const pre = box.current;
        if (pre !== null) pre.scrollTop = pre.scrollHeight;
    }, [text]);
    return (
        <pre ref={box} className="job-log-text" data-testid="job-log" tabIndex={0}>
            {text}
        </pre>
    );
}
