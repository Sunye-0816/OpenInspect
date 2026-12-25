// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 要填东西的对话框的外壳：打开时挡住后面的页面，按 Esc 等于取消。

import { type ReactNode, useEffect, useRef } from "react";

interface Props {
    title: string;
    className?: string;
    onCancel(): void;
    children: ReactNode;
}

export function ModalDialog({ title, className = "", onCancel, children }: Props) {
    const dialog = useRef<HTMLDialogElement>(null);
    useEffect(() => {
        const d = dialog.current;
        if (d !== null && !d.open) d.showModal();
    }, []);
    return (
        <dialog
            ref={dialog}
            className={`confirm-dialog form-dialog ${className}`}
            aria-label={title}
            onCancel={(e) => {
                // 里面选文件的窗口点了取消，也会冒上来一个 cancel。
                if (e.target !== e.currentTarget) return;
                e.preventDefault();
                onCancel();
            }}
        >
            <h2>{title}</h2>
            {children}
        </dialog>
    );
}
