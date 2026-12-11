// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 确认框：例如有没保存的改动时换工位、离开流程页。按 Esc 等于取消。

import { useEffect, useRef } from "react";

interface Props {
    title: string;
    message: string;
    confirmText: string;
    onConfirm(): void;
    onCancel(): void;
}

export function ConfirmDialog({ title, message, confirmText, onConfirm, onCancel }: Props) {
    const dialog = useRef<HTMLDialogElement>(null);
    useEffect(() => {
        const d = dialog.current;
        if (d !== null && !d.open) d.showModal();
    }, []);
    return (
        <dialog
            ref={dialog}
            className="confirm-dialog"
            aria-label={title}
            onCancel={(e) => {
                e.preventDefault();
                onCancel();
            }}
            data-testid="confirm-dialog"
        >
            <h2>{title}</h2>
            <p>{message}</p>
            <div className="actions">
                <button type="button" onClick={onCancel}>
                    取消
                </button>
                <button type="button" className="danger" onClick={onConfirm}>
                    {confirmText}
                </button>
            </div>
        </dialog>
    );
}
