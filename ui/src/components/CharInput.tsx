// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { useState } from "react";

// 一个字的输入框：里面已经有字时，再打一个就换掉，光标在前在后都一样。用输入法时等选好了字再算。
export function CharInput(props: { text: string; label: string; onChange(text: string): void }) {
    const [composing, setComposing] = useState<string | null>(null);
    const commit = (value: string) => {
        setComposing(null);
        const typed = [...value.replace(/\s/g, "")];
        const old = typed.indexOf(props.text);
        if (typed.length > 1 && old >= 0) typed.splice(old, 1);
        props.onChange(typed.at(-1) ?? "");
    };
    return (
        <input
            type="text"
            aria-label={props.label}
            value={composing ?? props.text}
            onChange={(e) => {
                if ((e.nativeEvent as InputEvent).isComposing) setComposing(e.target.value);
                else commit(e.target.value);
            }}
            onCompositionEnd={(e) => commit(e.currentTarget.value)}
            // 打完一个字顺手按回车，不能当成存。
            onKeyDown={(e) => {
                if (e.key === "Enter") e.preventDefault();
            }}
        />
    );
}
