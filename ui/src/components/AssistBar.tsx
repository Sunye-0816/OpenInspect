// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 图下面浮着的一条：助手算得怎么样了，收下还是不要；找相同时能调要多像才算。

import type { Assist } from "../annotate/useAssist";

export function AssistBar({ assist, onAccept }: { assist: Assist; onAccept(): void }) {
    const { find, kept, busy } = assist;
    const finding = assist.tool === "find";
    return (
        <div className="annotate-proposal" data-testid="proposal">
            <span role="status">{assist.text}</span>
            {finding && find.done && (
                <label>
                    宽松
                    <input
                        type="range"
                        aria-label="要多像才算"
                        min={0.3}
                        max={0.9}
                        step={0.05}
                        value={find.threshold}
                        onChange={(e) => find.setThreshold(Number(e.target.value))}
                    />
                    严格
                </label>
            )}
            <button
                type="button"
                className="primary"
                title="回车"
                disabled={kept.length === 0 || busy}
                onClick={onAccept}
            >
                {finding && kept.length > 0 ? `收下 ${kept.length} 个` : "收下"}
            </button>
            <button type="button" title="Esc" onClick={assist.clear}>
                不要
            </button>
        </div>
    );
}
