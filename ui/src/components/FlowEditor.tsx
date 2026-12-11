// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一个工位的流程：上面是编辑用的按钮和锁的状态，下面是流程图。点“编辑”锁定流程（别人在改时写明是谁、从什么
// 时候开始），锁上以后能改：从端口拉线，选中按 Delete 删，拖动节点，撤销、重做（Ctrl+Z、Ctrl+Y）。
// 点“完成”解锁，有没保存的改动时先确认。锁丢了时变成只读，改动留着，重新锁上还能接着改。
// 按工位和流程文件加 key：换工位就是换一个组件，锁跟着解开。

import { useCallback, useEffect, useMemo, useState } from "react";
import type { FlowFileInfo, LockInfo, OperatorInfo } from "../api/types";
import {
    connect,
    connectionError,
    disconnect,
    editProblems,
    removeNodes,
    setPositions,
} from "../flow/edit";
import { parseFlow } from "../flow/flowFile";
import { buildGraph, type FlowGraph } from "../flow/graph";
import { type History, record, redo, startHistory, undo } from "../flow/history";
import { placeNodes } from "../flow/layout";
import { flowLockOf, lockHolderText } from "../flow/locks";
import { useFlowLock } from "../flow/useFlowLock";
import { ConfirmDialog } from "./ConfirmDialog";
import { type CanvasEdit, FlowCanvas } from "./FlowCanvas";

type Json = Record<string, unknown>;

interface Props {
    station: string;
    file: FlowFileInfo;
    // 文件里的流程画成的图（还没改时画的就是它）。
    graph: FlowGraph;
    operators: ReadonlyMap<string, OperatorInfo>;
    locks: readonly LockInfo[];
    // 工程师、管理员才能改。
    canEdit: boolean;
}

// 一次编辑：original 是开始改时的内容（自动排的位置已经写进去），history 里是每一步改完的内容。
interface Session {
    original: Json;
    history: History<Json>;
}

function graphOf(content: Json, operators: ReadonlyMap<string, OperatorInfo>): FlowGraph {
    const parsed = parseFlow(content);
    return parsed.ok ? buildGraph(parsed.flow, operators) : { nodes: [], edges: [], problems: [] };
}

// 有没保存的改动时关页面、刷新页面，浏览器先问一下。
function useLeaveWarning(active: boolean) {
    useEffect(() => {
        if (!active) return;
        const warn = (e: BeforeUnloadEvent) => e.preventDefault();
        window.addEventListener("beforeunload", warn);
        return () => window.removeEventListener("beforeunload", warn);
    }, [active]);
}

export function FlowEditor(props: Props) {
    const { station, file, graph, operators, locks, canEdit } = props;
    const current = flowLockOf(locks, file.path);
    const { edit, error, start, finish } = useFlowLock(station, current);
    const [session, setSession] = useState<Session | null>(null);
    const [notice, setNotice] = useState<string | null>(null);
    const [confirmFinish, setConfirmFinish] = useState(false);

    const blockers = useMemo(() => editProblems(file.content), [file.content]);
    const content = session?.history.present ?? null;
    const shown = useMemo(
        () => (content === null ? graph : graphOf(content, operators)),
        [content, graph, operators],
    );
    const editable = edit.state === "held" && session !== null;
    const dirty = session !== null && session.history.present !== session.original;
    const otherHolder = edit.state === "off" || edit.state === "acquiring" ? current : null;

    useLeaveWarning(dirty);

    async function begin() {
        if (!(await start()) || session !== null) return;
        // 先把自动排的位置写进内容：不然挪一个节点、连一条线，没写位置的节点会跟着重排。
        const base = setPositions(file.content as Json, placeNodes(graph), true);
        setSession({ original: base, history: startHistory(base) });
    }

    async function end() {
        setConfirmFinish(false);
        setSession(null);
        setNotice(null);
        await finish();
    }

    const apply = useCallback((change: (content: Json) => Json) => {
        setNotice(null);
        setSession((s) => s && { ...s, history: record(s.history, change(s.history.present)) });
    }, []);
    const step = useCallback((f: (h: History<Json>) => History<Json>) => {
        setNotice(null);
        setSession((s) => s && { ...s, history: f(s.history) });
    }, []);

    // 撤销、重做的快捷键；在输入框里时留给输入框。
    useEffect(() => {
        if (!editable) return;
        function onKey(e: KeyboardEvent) {
            if (!(e.ctrlKey || e.metaKey) || e.altKey) return;
            const target = e.target instanceof Element ? e.target : null;
            if (target?.closest("input, textarea, select, [contenteditable]")) return;
            const key = e.key.toLowerCase();
            if (key === "z" && !e.shiftKey) {
                e.preventDefault();
                step(undo);
            } else if (key === "y" || (key === "z" && e.shiftKey)) {
                e.preventDefault();
                step(redo);
            }
        }
        window.addEventListener("keydown", onKey);
        return () => window.removeEventListener("keydown", onKey);
    }, [editable, step]);

    const canvasEdit: CanvasEdit | null = editable
        ? {
              connectionError: (key, target, port) => connectionError(shown, key, target, port),
              onConnect: (key, target, port) => apply((c) => connect(c, key, target, port)),
              onMove: (positions) => apply((c) => setPositions(c, positions)),
              onDelete: (nodes, edges) =>
                  apply((c) => {
                      let next = removeNodes(c, nodes);
                      for (const e of edges) {
                          if (!nodes.includes(e.target)) next = disconnect(next, e.target, e.port);
                      }
                      return next;
                  }),
              // 选中的节点：参数面板用（第 6 步最后一个 PR）。
              onSelect: () => undefined,
              onReject: setNotice,
          }
        : null;

    let status = "";
    if (edit.state === "held") {
        status = dirty
            ? "正在改：有改动还没保存。这个流程锁在你手里，别人这时不能改。"
            : "正在改：这个流程锁在你手里，别人这时不能改。";
    } else if (edit.state === "lost") {
        status = `${edit.reason}改动还留着，重新锁上就能接着改。`;
    } else if (otherHolder !== null) {
        status = `${lockHolderText(otherHolder)}。`;
    } else if (!canEdit) {
        status = "要改流程，先用工程师账号登录。";
    } else if (blockers.length > 0) {
        status = "流程文件里有界面认不全的地方（见上面），先手工改好才能在这里改。";
    }

    return (
        <>
            <div className="flow-edit-bar">
                {(edit.state === "off" || edit.state === "acquiring") && (
                    <button
                        type="button"
                        className="primary"
                        disabled={
                            !canEdit ||
                            otherHolder !== null ||
                            blockers.length > 0 ||
                            edit.state === "acquiring"
                        }
                        title={canEdit ? undefined : "用工程师账号登录以后才能改"}
                        onClick={() => void begin()}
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
                {session !== null && (edit.state === "held" || edit.state === "lost") && (
                    <>
                        <button
                            type="button"
                            onClick={() => (dirty ? setConfirmFinish(true) : void end())}
                            data-testid="flow-finish"
                        >
                            完成
                        </button>
                        <button
                            type="button"
                            disabled={!editable || session.history.past.length === 0}
                            title="Ctrl+Z"
                            onClick={() => step(undo)}
                            data-testid="flow-undo"
                        >
                            撤销
                        </button>
                        <button
                            type="button"
                            disabled={!editable || session.history.future.length === 0}
                            title="Ctrl+Y"
                            onClick={() => step(redo)}
                            data-testid="flow-redo"
                        >
                            重做
                        </button>
                    </>
                )}
                <span
                    className={edit.state === "lost" ? "flow-lock-status lost" : "flow-lock-status"}
                    role="status"
                    data-testid="flow-lock-status"
                >
                    {status}
                </span>
                {error !== null && (
                    <span className="error" role="alert" data-testid="flow-lock-error">
                        {error}
                    </span>
                )}
                {notice !== null && (
                    <span className="flow-edit-notice" role="alert" data-testid="flow-edit-notice">
                        {notice}
                    </span>
                )}
            </div>
            <div className="flow-canvas" data-testid="flow-canvas">
                {/* 文件变了就重新挂载，按新的流程适应窗口。 */}
                <FlowCanvas key={file.revision} graph={shown} edit={canvasEdit} />
            </div>
            {confirmFinish && (
                <ConfirmDialog
                    title="放弃改动"
                    message="有改动还没保存，点“完成”会丢掉这些改动。"
                    confirmText="丢掉改动"
                    onConfirm={() => void end()}
                    onCancel={() => setConfirmFinish(false)}
                />
            )}
        </>
    );
}
