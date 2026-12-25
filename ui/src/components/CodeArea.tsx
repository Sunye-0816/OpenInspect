// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 写脚本的输入框：左边是行号，出错的那一行标红，回车自动缩进，Tab 缩进。用键盘离开这个框：先按 Esc，再按 Tab。
// 不加编辑器的库；写长脚本的人用自己的编辑器写好再上传。

import { type KeyboardEvent, useEffect, useRef } from "react";
import { enterEdit, tabEdit, type TextEdit } from "../python";

interface Props {
    label: string;
    text: string;
    readOnly: boolean;
    errorLine: number | null;
    // 变了就跳到 errorLine 那一行。
    jumpKey: number;
    onChange(text: string): void;
    onSave(): void;
}

// 用浏览器的插入命令，撤销（Ctrl+Z）才照常能用；不支持的浏览器上直接换。
function applyEdit(area: HTMLTextAreaElement, edit: TextEdit, onChange: (text: string) => void) {
    area.setSelectionRange(edit.from, edit.to);
    const done =
        edit.text === ""
            ? document.execCommand("delete")
            : document.execCommand("insertText", false, edit.text);
    if (!done) {
        area.setRangeText(edit.text, edit.from, edit.to, "end");
        onChange(area.value);
    }
    area.setSelectionRange(...edit.select);
}

export function CodeArea(props: Props) {
    const { label, text, readOnly, errorLine, jumpKey, onChange, onSave } = props;
    const area = useRef<HTMLTextAreaElement>(null);
    const numbers = useRef<HTMLDivElement>(null);
    const leaving = useRef(false); // 按过 Esc，下一次 Tab 不缩进
    const lines = text.split("\n").length;

    useEffect(() => {
        const a = area.current;
        if (a === null || errorLine === null || jumpKey === 0) return;
        let start = 0;
        for (let line = 1; line < errorLine; ++line) {
            const next = a.value.indexOf("\n", start);
            if (next < 0) break;
            start = next + 1;
        }
        const end = a.value.indexOf("\n", start);
        a.focus();
        a.setSelectionRange(start, end < 0 ? a.value.length : end);
        const height = parseFloat(getComputedStyle(a).lineHeight);
        a.scrollTop = (errorLine - 1) * height - a.clientHeight / 2;
        a.scrollLeft = 0;
    }, [jumpKey, errorLine]);

    function onKeyDown(e: KeyboardEvent<HTMLTextAreaElement>) {
        const a = e.currentTarget;
        if (e.nativeEvent.isComposing) return; // 正在用输入法打字
        if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === "s") {
            e.preventDefault();
            onSave();
            return;
        }
        const leave = leaving.current;
        leaving.current = e.key === "Escape" || (leave && e.key === "Shift");
        if (readOnly || e.ctrlKey || e.metaKey || e.altKey) return;
        let edit: TextEdit | null = null;
        if (e.key === "Enter" && !e.shiftKey) {
            edit = enterEdit(a.value, a.selectionStart, a.selectionEnd);
        } else if (e.key === "Tab" && !leave) {
            edit = tabEdit(a.value, a.selectionStart, a.selectionEnd, e.shiftKey);
        } else {
            return;
        }
        e.preventDefault();
        if (edit !== null) applyEdit(a, edit, onChange);
    }

    return (
        <div className="code-area">
            <div ref={numbers} className="code-lines" aria-hidden="true">
                {Array.from({ length: lines }, (_, i) => (
                    <div key={i} className={i + 1 === errorLine ? "wrong" : undefined}>
                        {i + 1}
                    </div>
                ))}
            </div>
            <textarea
                ref={area}
                aria-label={label}
                value={text}
                readOnly={readOnly}
                spellCheck={false}
                autoComplete="off"
                autoCapitalize="off"
                wrap="off"
                onChange={(e) => onChange(e.target.value)}
                onKeyDown={onKeyDown}
                onScroll={(e) => {
                    if (numbers.current !== null) {
                        numbers.current.scrollTop = e.currentTarget.scrollTop;
                    }
                }}
            />
        </div>
    );
}
