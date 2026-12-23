// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 确认框：例如有没保存的改动时换工位、离开流程页。按 Esc 等于取消。danger：会丢东西，确认按钮用红色。

import { useEffect, useRef } from "react";

interface Props {
    title: string;
    message: string;
    confirmText: string;
    danger?: boolean;
    onConfirm(): void;
    onCancel(): void;
}

export function ConfirmDialog(props: Props) {
    const { title, message, confirmText, danger = true, onConfirm, onCancel } = props;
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
                <button type="button" className={danger ? "danger" : "primary"} onClick={onConfirm}>
                    {confirmText}
                </button>
            </div>
        </dialog>
    );
}
