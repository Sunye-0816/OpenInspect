// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 日志的最后几行，停在最下面。live：还会变，每 2 秒读一次。

import { useEffect, useRef, useState } from "react";
import { ApiError, describeError } from "../api/errors";

const REFRESH_MS = 2000;

interface Props {
    // 换了函数就重新读，用的地方要用 useCallback 包好。
    read(): Promise<{ lines: string[] }>;
    live: boolean;
}

export function LogText({ read, live }: Props) {
    const [text, setText] = useState("正在读日志…");
    const box = useRef<HTMLPreElement>(null);
    useEffect(() => {
        let cancelled = false;
        const load = () =>
            read().then(
                (log) => {
                    if (!cancelled) setText(log.lines.join("\n") || "日志是空的");
                },
                (e: unknown) => {
                    if (!cancelled)
                        setText(e instanceof ApiError ? describeError(e) : "读不了日志");
                },
            );
        void load();
        const timer = live ? setInterval(() => void load(), REFRESH_MS) : undefined;
        return () => {
            cancelled = true;
            clearInterval(timer);
        };
    }, [read, live]);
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
