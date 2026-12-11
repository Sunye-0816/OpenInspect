// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一个工位的流程：上面是编辑用的按钮和锁的状态，下面是流程图。点“编辑”锁定流程（别人在改时写明是谁、从什么
// 时候开始），点“完成”解锁；锁丢了时说明原因，可以重新锁上。按工位和流程文件加 key：换工位就是换一个组件，
// 锁跟着解开。

import type { FlowFileInfo, LockInfo } from "../api/types";
import type { FlowGraph } from "../flow/graph";
import { flowLockOf, lockHolderText } from "../flow/locks";
import { useFlowLock } from "../flow/useFlowLock";
import { FlowCanvas } from "./FlowCanvas";

interface Props {
    station: string;
    file: FlowFileInfo;
    graph: FlowGraph;
    locks: readonly LockInfo[];
    // 工程师、管理员才能改。
    canEdit: boolean;
}

export function FlowEditor({ station, file, graph, locks, canEdit }: Props) {
    const current = flowLockOf(locks, file.path);
    const { edit, error, start, finish } = useFlowLock(station, current);
    const otherHolder = edit.state === "off" || edit.state === "acquiring" ? current : null;

    return (
        <>
            <div className="flow-edit-bar">
                {(edit.state === "off" || edit.state === "acquiring") && (
                    <button
                        type="button"
                        className="primary"
                        disabled={!canEdit || otherHolder !== null || edit.state === "acquiring"}
                        title={canEdit ? undefined : "用工程师账号登录以后才能改"}
                        onClick={() => void start()}
                        data-testid="flow-edit"
                    >
                        {edit.state === "acquiring" ? "正在锁定…" : "编辑"}
                    </button>
                )}
                {edit.state === "lost" && (
                    <button
                        type="button"
                        className="primary"
                        onClick={() => void start()}
                        data-testid="flow-relock"
                    >
                        重新锁上
                    </button>
                )}
                {(edit.state === "held" || edit.state === "lost") && (
                    <button type="button" onClick={() => void finish()} data-testid="flow-finish">
                        完成
                    </button>
                )}
                <span
                    className={edit.state === "lost" ? "flow-lock-status lost" : "flow-lock-status"}
                    role="status"
                    data-testid="flow-lock-status"
                >
                    {edit.state === "held" && "正在改：这个流程锁在你手里，别人这时不能改。"}
                    {edit.state === "lost" && `${edit.reason}改动还留着，重新锁上就能接着改。`}
                    {otherHolder !== null && `${lockHolderText(otherHolder)}。`}
                    {edit.state === "off" &&
                        otherHolder === null &&
                        !canEdit &&
                        "要改流程，先用工程师账号登录。"}
                </span>
                {error !== null && (
                    <span className="error" role="alert" data-testid="flow-lock-error">
                        {error}
                    </span>
                )}
            </div>
            <div className="flow-canvas" data-testid="flow-canvas">
                {/* 文件变了就重新挂载，按新的流程适应窗口。 */}
                <FlowCanvas key={file.revision} graph={graph} />
            </div>
        </>
    );
}
