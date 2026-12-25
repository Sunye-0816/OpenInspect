// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 参数面板下面：选中节点这次试跑的结果（接口文档 3.11）。状态、耗时、出错原因，每个输出端口的简要，
// 点开看原始数据（第 6 节的写法）。

import { useState } from "react";
import type { OperatorInfo, TryNodeResult } from "../api/types";
import { nodeResultText, outputBrief, SKIPPED_TITLE } from "../flow/tryRun";
import type { OutputValue } from "../live/messages";
import { formatFixed } from "../text";

// 大批量检测结果只在展开端口时转成完整 JSON，收起时不保留大段文本。
export function RawOutput({ out }: { out: OutputValue }) {
    const [open, setOpen] = useState(false);
    return (
        <details onToggle={(event) => setOpen(event.currentTarget.open)}>
            <summary>原始数据</summary>
            {open && <pre>{JSON.stringify(out.value, null, 2) ?? "null"}</pre>}
        </details>
    );
}

function stateText(result: TryNodeResult): string {
    return result.state === "ok"
        ? `跑完了，用了 ${formatFixed(result.elapsed_ms)} ms。`
        : `${nodeResultText(result)}。`;
}

interface Props {
    result: TryNodeResult;
    info: OperatorInfo | undefined;
}

export function TryOutputs({ result, info }: Props) {
    const ports = Object.entries(result.outputs);
    const label = (port: string) => info?.outputs.find((p) => p.name === port)?.label ?? port;
    return (
        <section className="try-outputs" aria-label="试跑结果" data-testid="try-outputs">
            <h4>试跑结果{result.input ? " · " + result.input : ""}</h4>
            <p
                className={`try-state try-${result.state}`}
                title={result.state === "skipped" ? SKIPPED_TITLE : undefined}
            >
                {stateText(result)}
            </p>
            {ports.length > 0 && (
                <ul>
                    {ports.map(([port, out]) => (
                        <li key={port} data-port={port}>
                            <div className="try-output-head">
                                <span className="try-output-label">{label(port)}</span>
                                <code>{port}</code>
                            </div>
                            <div className="try-output-brief">
                                {outputBrief({ [port]: out }, 20)}
                            </div>
                            <RawOutput out={out} />
                        </li>
                    ))}
                </ul>
            )}
            {ports.length === 0 && result.state === "ok" && (
                <p className="placeholder">这个节点没有输出。</p>
            )}
        </section>
    );
}
