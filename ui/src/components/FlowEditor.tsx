// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一个工位的流程：上面是编辑用的按钮和锁的状态，下面是流程图。点“编辑”锁定流程（别人在改时写明是谁、从什么
// 时候开始），锁上以后能改：从左边的算子列表拖进画布加节点，从端口拉线，选中按 Delete 删，拖动节点，
// 勾流程输出，在右边的参数面板改参数和节点 ID，撤销、重做（Ctrl+Z、Ctrl+Y）。点“完成”解锁，有没保存的改动时
// 先确认。锁丢了时变成只读，改动留着，重新锁上还能接着改。按工位和流程文件加 key：换工位就是换一个组件，
// 锁跟着解开。

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import type { FlowFileInfo, LockInfo, OperatorInfo } from "../api/types";
import {
    addNode,
    connect,
    connectionError,
    disconnect,
    editProblems,
    flowOutputs,
    removeNodes,
    renameNode,
    resetParam,
    setFlowOutput,
    setParam,
    setPositions,
    suggestNodeId,
} from "../flow/edit";
import { parseFlow, type XY } from "../flow/flowFile";
import { buildGraph, type FlowGraph } from "../flow/graph";
import { type History, record, redo, startHistory, undo } from "../flow/history";
import { freeSpot, HEAD_HEIGHT, NODE_WIDTH, nodeSize, placeNodes } from "../flow/layout";
import { flowLockOf, lockHolderText } from "../flow/locks";
import { useFlowLock } from "../flow/useFlowLock";
import { ConfirmDialog } from "./ConfirmDialog";
import { type CanvasEdit, type CanvasHandle, FlowCanvas } from "./FlowCanvas";
import { OperatorPalette } from "./OperatorPalette";
import { ParamPanel } from "./ParamPanel";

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
    // 有没有没保存的改动（换工位、离开流程页时要确认）。
    onDirtyChange(dirty: boolean): void;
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
    const { station, file, graph, operators, locks, canEdit, onDirtyChange } = props;
    const current = flowLockOf(locks, file.path);
    const { edit, error, start, finish } = useFlowLock(station, current);
    const [session, setSession] = useState<Session | null>(null);
    const [notice, setNotice] = useState<string | null>(null);
    const [confirmFinish, setConfirmFinish] = useState(false);
    // 画布上选中的节点，参数面板显示只选了一个时的那个。
    const [selected, setSelected] = useState<ReadonlySet<string>>(new Set());
    const canvas = useRef<CanvasHandle>(null);

    const blockers = useMemo(() => editProblems(file.content), [file.content]);
    const content = session?.history.present ?? null;
    const shown = useMemo(
        () => (content === null ? graph : graphOf(content, operators)),
        [content, graph, operators],
    );
    const editable = edit.state === "held" && session !== null;
    const dirty = session !== null && session.history.present !== session.original;
    const otherHolder = edit.state === "off" || edit.state === "acquiring" ? current : null;

    // 回调可能每次渲染都是新的：放在 ref 里，只在 dirty 变了、离开时通知。
    const reportDirty = useRef(onDirtyChange);
    reportDirty.current = onDirtyChange;
    useEffect(() => reportDirty.current(dirty), [dirty]);
    useEffect(() => () => reportDirty.current(false), []);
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
        setSelected(new Set());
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

    // 新节点标题的中间放在 at：拖进来的放在鼠标放下的地方；点一下加的（at 是画布中间）和别的节点叠在一起时，
    // 就近挪到空地上。
    function add(op: string, at: XY, avoidOthers: boolean) {
        if (content === null) return;
        // 加完选中它，参数面板显示它的参数。ID 和 addNode 按现在的内容起的一样。
        setSelected(new Set([suggestNodeId(content, op)]));
        apply((c) => {
            const want = { x: at.x - NODE_WIDTH / 2, y: at.y - HEAD_HEIGHT / 2 };
            const added = addNode(c, op, want);
            if (!avoidOthers) return added.content;
            // 先加上，按画出来的图量新节点的大小和别的节点在哪，再从原来的内容加到空地上。
            const g = graphOf(added.content, operators);
            const placed = placeNodes(g);
            const view = g.nodes.find((n) => n.id === added.id);
            if (view === undefined) return added.content;
            const others = g.nodes
                .filter((n) => n.id !== added.id)
                .map((n) => ({ at: placed.get(n.id) ?? { x: 0, y: 0 }, size: nodeSize(n) }));
            return addNode(c, op, freeSpot(want, nodeSize(view), others)).content;
        });
    }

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
              onDropOperator: (op, at) => add(op, at, false),
              onSelect: (nodes) => setSelected(new Set(nodes)),
              onToggleOutput: (node, port) =>
                  apply((c) => {
                      const g = graphOf(c, operators);
                      const key = `${node}.${port}`;
                      return setFlowOutput(c, g, key, !flowOutputs(c, g).includes(key));
                  }),
              onReject: setNotice,
          }
        : null;

    // 参数面板显示的节点：选中的里面还在的只有一个时是它。
    const selectedViews = shown.nodes.filter((n) => selected.has(n.id));
    const pickedCount = selectedViews.length;
    const picked = pickedCount === 1 ? (selectedViews[0] ?? null) : null;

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
            <div className="flow-work">
                {session !== null && (
                    <OperatorPalette
                        operators={[...operators.values()]}
                        disabled={!editable}
                        onAdd={(op) =>
                            add(op, canvas.current?.viewCenter() ?? { x: 0, y: 0 }, true)
                        }
                    />
                )}
                <div className="flow-canvas" data-testid="flow-canvas">
                    {/* 文件变了、开始改或改完（多了、少了算子列表，画布变宽变窄）就重新挂载，适应窗口。 */}
                    <FlowCanvas
                        key={`${file.revision}\n${session !== null}`}
                        ref={canvas}
                        graph={shown}
                        edit={canvasEdit}
                        selected={selected}
                    />
                </div>
                {session !== null && content !== null && (
                    <ParamPanel
                        key={picked?.id ?? ""}
                        node={picked}
                        count={pickedCount}
                        info={picked === null ? undefined : operators.get(picked.op)}
                        content={content}
                        editable={editable}
                        onSet={(name, value) => {
                            if (picked !== null) apply((c) => setParam(c, picked.id, name, value));
                        }}
                        onReset={(name) => {
                            if (picked !== null) apply((c) => resetParam(c, picked.id, name));
                        }}
                        onRename={(to) => {
                            if (picked === null) return;
                            const from = picked.id;
                            apply((c) => renameNode(c, from, to));
                            // 改名后还选着它，参数面板接着显示它。
                            setSelected(new Set([to]));
                        }}
                    />
                )}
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
