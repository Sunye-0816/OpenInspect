// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { useState } from "react";
import { createPortal } from "react-dom";
import { ModalDialog } from "./ModalDialog";

// 旧记录不一定来自当前配置的驱动，运行页和记录页都说明两种计时起点。
export function LatencyLabel({ p95 = false }: { p95?: boolean }) {
    const [open, setOpen] = useState(false);
    const close = () => setOpen(false);
    return (
        <>
            <button
                type="button"
                className="latency-label"
                aria-label={p95 ? "延迟 p95 说明" : "延迟说明"}
                aria-haspopup="dialog"
                onClick={() => setOpen(true)}
            >
                {p95 ? "延迟 p95" : "延迟"}
            </button>
            {open &&
                createPortal(
                    <ModalDialog title="延迟计时范围" onCancel={close}>
                        <p>从本件最早的图像时间戳算到流程结束，单位为毫秒。</p>
                        <p>
                            直连相机通常从图像头包到达时起算。厂商驱动（GenTL）的时间戳取自整帧就绪通知，不含此前的传图时间。多相机时，整件延迟包含从最早时间戳开始等待其他相机的时间。
                        </p>
                        <p>
                            单相机没有时间戳时显示流程耗时。验收整机节拍，请另测从触发到结果有效的时间。
                        </p>
                        {p95 && <p>p95 表示约 95% 的有效样本不超过这个值，出错的件不参与统计。</p>}
                        <div className="actions">
                            <button type="button" onClick={close}>
                                关闭
                            </button>
                        </div>
                    </ModalDialog>,
                    document.body,
                )}
        </>
    );
}
