// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面的右侧“调参数”栏（接口文档 3.30）：不盖住运行画面，改参数后点“应用”在不停止运行的情况下
// 从下一件起生效，同时存进流程文件，并支持“改回去”。打开时锁定流程，关掉、换工位或离开运行页时解锁。

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type {
    FlowFileInfo,
    FlowParamChange,
    FlowParamsApplied,
    LockInfo,
    OperatorInfo,
    StationRun,
} from "../api/types";
import {
    applyChangesToFlowContent,
    collectPendingChanges,
    diskRevision,
    effectiveParamState,
    type FlowConfigEvent,
    paramKey,
    pruneMatchingEdits,
    scanLiveParams,
    toApiChanges,
    toRevertChanges,
    withParamEdit,
} from "../flow/liveParams";
import {
    type LiveParamError,
    liveParamErrorOf,
    LOCK_LOST_TEXT,
    lockedByText,
    STALE_RUN_TEXT,
} from "../flow/liveParamErrors";
import { flowLockOf } from "../flow/locks";
import { useFlowLock } from "../flow/useFlowLock";
import { ParamRow } from "./ParamRow";

type Json = Record<string, unknown>;

interface Props {
    station: StationRun;
    running: boolean;
    locks: readonly LockInfo[];
    flowConfigEvent: FlowConfigEvent | null;
    authPaused: boolean;
    // 有没应用的改动、正在应用时告诉外面：这时关掉、换工位、换页面要先问或者先等。
    onUnsavedChange(unsaved: boolean): void;
    onBusyChange(busy: boolean): void;
    onClose(): void;
}

type FlowLoad =
    | { state: "loading" }
    | { state: "failed"; message: string }
    // seq：开始读的时候收到的最后一条 config_changed 的号，见 diskRevision()。
    | { state: "ready"; file: FlowFileInfo; seq: number };

interface LastApply {
    applied: FlowParamsApplied[];
    // 最近一次应用对应的“改回去”参数列表；已经改回去以后为 null。
    revertChanges: FlowParamChange[] | null;
}

function fileName(path: string): string {
    return path.split(/[\\/]/).pop() ?? path;
}

function errorText(e: unknown): string {
    return e instanceof ApiError ? describeError(e) : String(e);
}

function isRecord(v: unknown): v is Json {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

export function LiveParamsDrawer({
    station,
    running,
    locks,
    flowConfigEvent,
    authPaused,
    onUnsavedChange,
    onBusyChange,
    onClose,
}: Props) {
    const [operators, setOperators] = useState<ReadonlyMap<string, OperatorInfo> | null>(null);
    const [flow, setFlow] = useState<FlowLoad>({ state: "loading" });
    const [edits, setEdits] = useState<Map<string, unknown>>(() => new Map());
    const [invalidCount, setInvalidCount] = useState(0);
    const [pendingCount, setPendingCount] = useState(0);
    const [inputResetKey, setInputResetKey] = useState(0);
    const [busy, setBusy] = useState(false);
    const [applyError, setApplyError] = useState<LiveParamError | null>(null);
    const [lastApply, setLastApply] = useState<LastApply | null>(null);
    const [externalNotice, setExternalNotice] = useState<string | null>(null);

    // 栏里这一份的 revision：推送里是同一个版本（自己应用的、已经重新读过的）就不用管。
    const shownRevisionRef = useRef<string | null>(null);
    const applyingRef = useRef(false);
    const deferredEventRef = useRef<FlowConfigEvent | null>(null);
    // 刚应用完的新版本：在 GET /run 或 WS config_changed 刷回 station.flow_revision 之前不误报文件已改。
    const lastAppliedRevRef = useRef<string | null>(null);
    const editsRef = useRef(edits);
    editsRef.current = edits;
    const draftCountRef = useRef(0);
    draftCountRef.current = invalidCount + pendingCount;
    const eventSeqRef = useRef(0);
    eventSeqRef.current = flowConfigEvent?.seq ?? 0;

    const flowPath = flow.state === "ready" ? flow.file.path : null;
    const currentLock = flowPath === null ? null : flowLockOf(locks, flowPath);
    const lock = useFlowLock(station.id, currentLock, false, authPaused);

    const onInvalidChange = useCallback(
        (delta: 1 | -1) => setInvalidCount((n) => Math.max(0, n + delta)),
        [],
    );
    const onPendingChange = useCallback(
        (delta: 1 | -1) => setPendingCount((n) => Math.max(0, n + delta)),
        [],
    );

    const showFile = useCallback((file: FlowFileInfo, seq: number) => {
        shownRevisionRef.current = file.revision;
        setFlow({ state: "ready", file, seq });
    }, []);

    const loadFlow = useCallback(
        async (keepEdits: boolean): Promise<FlowFileInfo | null> => {
            const seq = eventSeqRef.current;
            try {
                const file = await api.flow(station.id);
                showFile(file, seq);
                if (!keepEdits) {
                    setEdits(new Map());
                    setInputResetKey((n) => n + 1);
                    setExternalNotice(null);
                    setApplyError(null);
                }
                return file;
            } catch (e) {
                if (!keepEdits) setFlow({ state: "failed", message: errorText(e) });
                return null;
            }
        },
        [station.id, showFile],
    );

    // 初次打开并行读取注册表和流程文件。
    useEffect(() => {
        let cancelled = false;
        const seq = eventSeqRef.current;
        Promise.all([api.registry(), api.flow(station.id)]).then(
            ([reg, file]) => {
                if (cancelled) return;
                setOperators(new Map(reg.operators.map((o) => [o.name, o])));
                showFile(file, seq);
            },
            (e: unknown) => {
                if (cancelled) return;
                setFlow({ state: "failed", message: errorText(e) });
            },
        );
        return () => {
            cancelled = true;
        };
    }, [station.id, showFile]);

    // 读到流程文件后自动锁定一次。
    const autoLockedRef = useRef(false);
    const lockStartRef = useRef(lock.start);
    lockStartRef.current = lock.start;
    useEffect(() => {
        if (flow.state !== "ready" || autoLockedRef.current || authPaused) return;
        autoLockedRef.current = true;
        void lockStartRef.current();
    }, [flow.state, authPaused]);

    // 一旦运行状态同步了刚应用的版本（或停机），清掉过渡标记。
    useEffect(() => {
        if (!running || station.flow_revision === lastAppliedRevRef.current) {
            lastAppliedRevRef.current = null;
        }
    }, [running, station.flow_revision]);

    const handleExternalFlowEvent = useCallback(
        (ev: FlowConfigEvent) => {
            if (!ev.stations.includes(station.id)) return;
            if (ev.revision !== null && ev.revision === shownRevisionRef.current) return;
            const hasUnsaved = editsRef.current.size > 0 || draftCountRef.current > 0;
            if (!hasUnsaved) {
                setLastApply(null);
                void loadFlow(false);
            } else {
                setExternalNotice(`${ev.by ?? "别人"} 改过这个流程`);
            }
        },
        [station.id, loadFlow],
    );

    // 监听外部 config_changed（what === "flow"）。
    const seenEventSeqRef = useRef<number>(flowConfigEvent?.seq ?? 0);
    useEffect(() => {
        if (flowConfigEvent === null || flowConfigEvent.seq <= seenEventSeqRef.current) return;
        seenEventSeqRef.current = flowConfigEvent.seq;
        if (!flowConfigEvent.stations.includes(station.id)) return;
        if (applyingRef.current) {
            deferredEventRef.current = flowConfigEvent;
            return;
        }
        handleExternalFlowEvent(flowConfigEvent);
    }, [flowConfigEvent, station.id, handleExternalFlowEvent]);

    const content: Json = useMemo(
        () => (flow.state === "ready" && isRecord(flow.file.content) ? flow.file.content : {}),
        [flow],
    );

    const scan = useMemo(
        () =>
            operators === null
                ? { groups: [], hasUnknownOperators: false }
                : scanLiveParams(content, operators),
        [content, operators],
    );

    const pendingItems = useMemo(
        () => collectPendingChanges(content, scan.groups, edits),
        [content, scan.groups, edits],
    );

    // 磁盘上的文件和正在跑的不一样。别人用同一个接口改了、只是栏里这一份旧了的不算：不用停止运行。
    const onDisk =
        flow.state === "ready"
            ? diskRevision(
                  station.id,
                  { revision: flow.file.revision, seq: flow.seq },
                  flowConfigEvent,
              )
            : null;
    const staleRun =
        running &&
        onDisk !== null &&
        station.flow_revision !== undefined &&
        station.flow_revision !== null &&
        station.flow_revision !== onDisk &&
        onDisk !== lastAppliedRevRef.current;

    const held = lock.edit.state === "held";
    const editable = held && !busy && !staleRun;
    const editedHasProblem = pendingItems.some((item) => item.problem !== null);
    const canApply = editable && pendingItems.length > 0 && invalidCount === 0 && !editedHasProblem;
    const unsaved = pendingItems.length > 0 || invalidCount > 0;
    const canDiscard = !busy && (unsaved || pendingCount > 0);

    useEffect(() => onUnsavedChange(unsaved), [unsaved, onUnsavedChange]);
    useEffect(() => onBusyChange(busy), [busy, onBusyChange]);
    useEffect(
        () => () => {
            onUnsavedChange(false);
            onBusyChange(false);
        },
        [onUnsavedChange, onBusyChange],
    );

    function handleEdit(nodeId: string, def: OperatorInfo["params"][number], next: unknown) {
        setEdits((prev) => withParamEdit(prev, content, nodeId, def, next));
        setApplyError((prev) =>
            prev !== null && prev.node === nodeId && prev.param === def.name ? null : prev,
        );
    }

    function discard() {
        setEdits(new Map());
        setApplyError(null);
        setInputResetKey((n) => n + 1);
    }

    async function submitChanges(
        changes: readonly FlowParamChange[],
        revertChanges: FlowParamChange[] | null,
        isRevert: boolean,
    ) {
        if (flow.state !== "ready" || changes.length === 0) return;
        setBusy(true);
        setApplyError(null);
        applyingRef.current = true;
        deferredEventRef.current = null;
        const seq = eventSeqRef.current;
        try {
            const saved = await api.putFlowParams(station.id, changes, flow.file.revision);
            if (saved.applied.some((a) => a.station === station.id)) {
                lastAppliedRevRef.current = saved.revision;
            }
            const nextContent = applyChangesToFlowContent(flow.file.content, changes);
            showFile(
                {
                    ...flow.file,
                    revision: saved.revision,
                    shared_with: saved.shared_with,
                    content: nextContent,
                },
                seq,
            );
            setEdits(new Map());
            setInputResetKey((n) => n + 1);
            setExternalNotice(null);
            setLastApply({ applied: saved.applied, revertChanges });
            const deferred = deferredEventRef.current as FlowConfigEvent | null;
            deferredEventRef.current = null;
            if (deferred !== null) handleExternalFlowEvent(deferred);
        } catch (e) {
            const err = liveParamErrorOf(e);
            setApplyError(err);
            if (err.uncertain) {
                // 上一次的“改回去”是相对上一次的值，这次要是改成了就不对了。
                setLastApply(null);
                // 连不上或超时，不知道有没有改成：重新读一遍流程确认，绝不自动重发。
                const reloaded = await loadFlow(true);
                if (reloaded !== null && isRecord(reloaded.content) && operators !== null) {
                    if (!isRevert) {
                        const reloadedScan = scanLiveParams(reloaded.content, operators);
                        setEdits((prev) =>
                            pruneMatchingEdits(prev, reloaded.content as Json, reloadedScan.groups),
                        );
                        setInputResetKey((n) => n + 1);
                    }
                    setExternalNotice(null);
                }
            }
            const deferred = deferredEventRef.current as FlowConfigEvent | null;
            deferredEventRef.current = null;
            if (deferred !== null) handleExternalFlowEvent(deferred);
        } finally {
            applyingRef.current = false;
            setBusy(false);
        }
    }

    // 锁状态提示：别人锁着或锁丢了，留着改动并给“重新锁上”。
    let lockBanner: { text: string; showRelock: boolean; lost: boolean } | null = null;
    if (flow.state === "ready" && !held) {
        if (lock.edit.state === "acquiring") {
            lockBanner = { text: "正在锁定流程…", showRelock: false, lost: false };
        } else if (currentLock !== null) {
            lockBanner = {
                text: lockedByText(currentLock.user),
                showRelock: true,
                lost: true,
            };
        } else if (lock.edit.state === "lost") {
            lockBanner = { text: LOCK_LOST_TEXT, showRelock: true, lost: true };
        } else if (lock.error !== null) {
            lockBanner = { text: lock.error, showRelock: true, lost: true };
        }
    }

    // 应用后的提示文字。
    let appliedText: string | null = null;
    if (lastApply !== null) {
        const myApplied =
            lastApply.applied.find((a) => a.station === station.id) ?? lastApply.applied[0];
        appliedText =
            myApplied !== undefined
                ? `从第 ${myApplied.from_seq} 件起用新参数`
                : "存好了，下次开始运行时用";
    }

    const rowErrorTarget =
        applyError !== null && applyError.node !== null && applyError.param !== null
            ? paramKey(applyError.node, applyError.param)
            : null;

    return (
        <aside className="live-params-drawer" data-testid="live-params-drawer">
            <header className="live-params-head">
                <div className="live-params-title">
                    <h3>{station.id} · 调参数</h3>
                    {flow.state === "ready" && (
                        <span className="live-params-file" title={flow.file.path}>
                            {fileName(flow.file.path)}
                        </span>
                    )}
                </div>
                <button
                    type="button"
                    className="live-params-close"
                    data-testid="live-params-close"
                    disabled={busy}
                    onClick={onClose}
                >
                    关闭
                </button>
            </header>

            <div className="live-params-banners">
                {flow.state === "ready" && flow.file.shared_with.length > 0 && (
                    <p className="live-params-note" data-testid="live-params-shared">
                        工位 {flow.file.shared_with.join("、")} 也用这个流程，会一起改
                    </p>
                )}
                {staleRun && (
                    <p
                        className="live-params-warn"
                        role="alert"
                        data-testid="live-params-stale-run"
                    >
                        {STALE_RUN_TEXT}
                    </p>
                )}
                {externalNotice !== null && (
                    <div
                        className="live-params-warn"
                        role="status"
                        data-testid="live-params-external-change"
                    >
                        <span>{externalNotice}</span>
                        <button
                            type="button"
                            onClick={() => {
                                setLastApply(null);
                                void loadFlow(false);
                            }}
                        >
                            重新读取
                        </button>
                    </div>
                )}
                {lockBanner !== null && (
                    <div
                        className={lockBanner.lost ? "live-params-warn" : "live-params-note"}
                        role="status"
                        data-testid="live-params-lock-status"
                    >
                        <span>{lockBanner.text}</span>
                        {lockBanner.showRelock && !authPaused && (
                            <button
                                type="button"
                                data-testid="live-params-relock"
                                onClick={() => void lock.start()}
                            >
                                重新锁上
                            </button>
                        )}
                    </div>
                )}
                {applyError !== null && (
                    <div className="live-params-error" role="alert" data-testid="live-params-error">
                        <p>{applyError.text}</p>
                        {applyError.detail !== null && rowErrorTarget === null && (
                            <code>{applyError.detail}</code>
                        )}
                        <div className="live-params-error-actions">
                            {applyError.needsRelock && !authPaused && (
                                <button
                                    type="button"
                                    data-testid="live-params-error-relock"
                                    onClick={() => {
                                        setApplyError(null);
                                        void lock.start();
                                    }}
                                >
                                    重新锁上
                                </button>
                            )}
                            {(applyError.needsReload || applyError.uncertain) && (
                                <button
                                    type="button"
                                    data-testid="live-params-error-reload"
                                    onClick={() => {
                                        setLastApply(null);
                                        void loadFlow(false);
                                    }}
                                >
                                    重新读取
                                </button>
                            )}
                        </div>
                    </div>
                )}
            </div>

            <div className="live-params-body">
                {flow.state === "loading" && <p className="placeholder">正在读流程…</p>}
                {flow.state === "failed" && <p className="error">读不了流程：{flow.message}</p>}
                {flow.state === "ready" && scan.groups.length === 0 && (
                    <p className="placeholder" data-testid="live-params-empty">
                        这个流程里没有可以在运行中改的参数
                        {scan.hasUnknownOperators ? "（部分算子的插件未加载）" : ""}。
                    </p>
                )}
                {flow.state === "ready" &&
                    scan.groups.map((group) => {
                        const advancedOpen = group.advanced.some((def) => {
                            const key = paramKey(group.nodeId, def.name);
                            const st = effectiveParamState(content, group.nodeId, def, edits);
                            return edits.has(key) || st.problem !== null || rowErrorTarget === key;
                        });
                        const renderRow = (def: OperatorInfo["params"][number]) => {
                            const key = paramKey(group.nodeId, def.name);
                            const st = effectiveParamState(content, group.nodeId, def, edits);
                            const rowErr =
                                rowErrorTarget === key
                                    ? (applyError?.detail ?? applyError?.text)
                                    : null;
                            return (
                                <ParamRow
                                    key={`${inputResetKey}-${group.nodeId}-${def.name}`}
                                    def={def}
                                    nodeId={group.nodeId}
                                    content={content}
                                    info={group.op}
                                    editable={editable}
                                    overrideState={st}
                                    modified={edits.has(key)}
                                    serverError={rowErr}
                                    liveCommit
                                    onSet={(_, value) => handleEdit(group.nodeId, def, value)}
                                    onReset={() => handleEdit(group.nodeId, def, null)}
                                    onInvalidChange={onInvalidChange}
                                    onPendingChange={onPendingChange}
                                />
                            );
                        };
                        return (
                            <section
                                key={group.nodeId}
                                className="live-params-node"
                                data-node={group.nodeId}
                            >
                                <div className="live-params-node-head">
                                    <h4>{group.op.label || group.op.name}</h4>
                                    <code>{group.nodeId}</code>
                                </div>
                                {group.common.length > 0 && (
                                    <ul className="param-list">{group.common.map(renderRow)}</ul>
                                )}
                                {group.advanced.length > 0 && (
                                    <details
                                        className="param-more"
                                        open={advancedOpen || group.common.length === 0}
                                    >
                                        <summary>更多参数（{group.advanced.length}）</summary>
                                        <ul className="param-list">
                                            {group.advanced.map(renderRow)}
                                        </ul>
                                    </details>
                                )}
                            </section>
                        );
                    })}
                {flow.state === "ready" && (
                    <p className="live-params-hint" data-testid="live-params-hint">
                        模型、设备、PLC 地址要先停止运行，到流程页改。
                    </p>
                )}
            </div>

            <footer className="live-params-foot">
                {pendingItems.length > 0 && (
                    <ul className="live-params-changes" data-testid="live-params-changes">
                        {pendingItems.map((item) => (
                            <li key={`${item.nodeId}-${item.def.name}`}>
                                <span className="change-name">{item.label}</span>{" "}
                                <span className="change-diff">
                                    {item.oldText} → {item.newText}
                                </span>
                            </li>
                        ))}
                    </ul>
                )}
                {pendingItems.length === 0 && appliedText !== null && (
                    <div className="live-params-applied" data-testid="live-params-applied">
                        <span>{appliedText}</span>
                        {lastApply?.revertChanges !== null && (
                            <button
                                type="button"
                                data-testid="live-params-revert"
                                disabled={!editable}
                                onClick={() =>
                                    void submitChanges(lastApply!.revertChanges!, null, true)
                                }
                            >
                                改回去
                            </button>
                        )}
                    </div>
                )}
                <div className="live-params-actions">
                    <button
                        type="button"
                        className="primary"
                        data-testid="live-params-apply"
                        disabled={!canApply}
                        onClick={() =>
                            void submitChanges(
                                toApiChanges(pendingItems),
                                toRevertChanges(pendingItems),
                                false,
                            )
                        }
                    >
                        {busy ? "正在应用…" : "应用"}
                    </button>
                    <button
                        type="button"
                        data-testid="live-params-discard"
                        disabled={!canDiscard}
                        onClick={discard}
                    >
                        放弃
                    </button>
                </div>
            </footer>
        </aside>
    );
}
