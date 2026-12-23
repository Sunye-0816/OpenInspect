// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 对话框里先传一个大文件，再用它的编号开始任务。同一个文件只传一次；对话框关了还没用上的让服务删掉。

import { useEffect, useRef, useState } from "react";
import { api } from "./api/client";

export interface FileUpload {
    // 正在传时是传了的比例（0~1），没在传时为 null。
    progress: number | null;
    // 传文件，返回编号。对话框中途关了时不返回，抛 AbortError。
    send(file: File): Promise<string>;
    // 不用再管传好的文件了：任务拿去用了，或者服务上已经没有了。
    forget(): void;
}

export function useFileUpload(): FileUpload {
    const [progress, setProgress] = useState<number | null>(null);
    const kept = useRef<{ file: File; id: string } | null>(null);
    const abort = useRef<AbortController | null>(null);

    function drop() {
        // 删不掉也没关系，服务 24 小时后自己清。
        if (kept.current !== null) void api.deleteUpload(kept.current.id).catch(() => undefined);
        kept.current = null;
    }

    useEffect(
        () => () => {
            abort.current?.abort();
            drop();
        },
        [],
    );

    async function send(file: File): Promise<string> {
        if (kept.current?.file === file) return kept.current.id;
        drop();
        const control = new AbortController();
        abort.current = control;
        setProgress(0);
        try {
            const { id } = await api.upload(
                file,
                file.name,
                (sent) => setProgress(Math.min(1, sent / Math.max(1, file.size))),
                control.signal,
            );
            kept.current = { file, id };
            return id;
        } finally {
            if (!control.signal.aborted) setProgress(null);
        }
    }

    const forget = () => {
        kept.current = null;
    };
    return { progress, send, forget };
}
