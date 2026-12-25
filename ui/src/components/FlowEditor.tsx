// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一个工位的流程：上面是编辑用的按钮和锁的状态，下面是流程图。点“编辑”锁定流程（别人在改时写明是谁、从什么
// 时候开始），锁上以后能改：从左边的算子列表拖进画布加节点，从端口拉线，选中按 Delete 删，拖动节点，
// 勾流程输出，在右边的参数面板改参数和节点 ID、选工件编号取自哪个输出，撤销、重做（Ctrl+Z、Ctrl+Y）。点“保存”（Ctrl+S）先在界面上
// 查一遍，有问题就列出来（点一项选中那个节点），没问题再写回服务；出错时说明原因，能对应到节点的把节点标红、
// 选中。点“完成”解锁，有没保存的改动时先确认。锁丢了时变成只读，改动留着，重新锁上还能接着改。
// 流程文件还不在时按钮叫“新建流程”，从流程页给的空流程开始改，第一次保存时建文件。
// 按工位和流程文件加 key：换工位就是换一个组件，锁跟着解开。

import { useCallback, useEffect, useLayoutEffect, useMemo, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError, isTokenRejected } from "../api/errors";
import type { FlowFileInfo, FontInfo, LockInfo, OperatorInfo, RunStateName } from "../api/types";
import { flowProblems, flowWarnings } from "../flow/check";
import {
    addNode,
    connect,
    connectionError,
    disconnect,
    editProblems,
    flowOutputs,
    nodeIds,
    removeNodes,
    renameNode,
    resetParam,
    setFlowOutput,
    setParam,
    setPartIdFrom,
    setPositions,
    suggestNodeId,
} from "../flow/edit";
import { parseFlow, partIdFrom, type XY } from "../flow/flowFile";
import { buildGraph, type FlowGraph, textOutputs } from "../flow/graph";
import { type History, record, redo, startHistory, undo } from "../flow/history";
import { freeSpot, HEAD_HEIGHT, NODE_WIDTH, nodeSize, placeNodes } from "../flow/layout";
import { flowLockOf, lockHolderText, sameLock } from "../flow/locks";
import {
    applyInputChanges,
    type CameraRename,
    changesText,
    inputChanges,
    newInputPositions,
} from "../flow/matchCameras";
import { writtenParams } from "../flow/params";
import { missingFlowMeta, type SaveError, saveErrorOf, saveNeedsReload } from "../flow/saveErrors";
import { filterTryNodes, reuseNodeKeys } from "../flow/tryRun";
import { useFlowLock } from "../flow/useFlowLock";
import { fileAt, parentDir, relativePath } from "../models";
import type { TryImage } from "../tryImages";
import { ConfirmDialog } from "./ConfirmDialog";
import { type CanvasEdit, type CanvasHandle, FlowCanvas } from "./FlowCanvas";
import { OperatorPalette } from "./OperatorPalette";
import { ParamPanel } from "./ParamPanel";
import { TeachFontDialog } from "./TeachFontDialog";
import { TryPanel, type TryResultSnapshot } from "./TryPanel";
import { ReplayPanel } from "./ReplayPanel";

type Json = Record<string, unknown>;

const CONNECTING_NOTE = "正在连接检测服务，连上以后才能保存、试跑，可以先改着。";
const AUTH_PAUSED_NOTE = "登录已失效，重新登录后才能保存、试跑，改动还留着。";
const AUTH_PAUSED_STATUS = "登录已失效（服务重启过，或者账号改了）。重新登录后接着改，改动还留着。";
const RUNNING_NOTE =
    "正在运行：停止运行以后才能保存、试跑（试跑会和产线抢 CPU、显卡），可以先改着。";
// 连续按方向键挪同一批节点，间隔不超过这个毫秒数时合成一步撤销。
const ARROW_MERGE_MS = 1000;

interface Props {
    recordId?: number;
    station: string;
    file: FlowFileInfo;
    // 文件里的流程画成的图（还没改时画的就是它）。
    graph: FlowGraph;
    operators: ReadonlyMap<string, OperatorInfo>;
    // 每个工位的相机名（工位文件里相机的 input），第一台是主相机。
    cameras: ReadonlyMap<string, readonly string[]>;
    // 打开流程页以后在相机窗口里改过、删过的相机名，流程保存以后清空。
    renames: readonly CameraRename[];
    locks: readonly LockInfo[];
    // 运行状态；还不知道时为 null。正在运行（包括正在开始、正在停止）时不能保存、试跑（接口文档 3.5、3.11），
    // 可以接着改。
    runState: RunStateName | null;
    // 工位文件变更次数（config_changed what="station_file"），编辑中据此重读路径和共用名单。
    stationFileKey: number;
    // 收到 welcome（含重连）的次数，试跑面板据此核对留帧。
    welcomeCount: number;
    // 快照已标记过期，等重新读完新版本前不让直接点“编辑”。
    reloading?: boolean;
    // 工程师、管理员才能改；管理员能强制解开别人的锁。
    canEdit: boolean;
    isAdmin?: boolean;
    // 登录已失效且暂存未保存草稿，等待重新登录（只读、停发续期/保存/试跑）。
    authPaused?: boolean;
    onRelogin?: () => void;
    // 有没有没保存的改动（换工位、离开流程页时要确认）。
    onDirtyChange(dirty: boolean): void;
    // 是不是正在改（点了“编辑”到点“完成”）：正在改时流程页先不重新读流程，免得改到一半的东西没了。
    onEditingChange(editing: boolean): void;
    // 保存好了：文件变了，改完以后流程页要重新读一遍。
    onSaved(): void;
    // 遇到 412 或文件已消失：放弃改动后必须先重读到新版本才能再编辑。
    onNeedsReload(): void;
    // 编辑期间工位文件变更重读到的最新共用名单，同步给外层提示条。
    onSharedWithChange(sharedWith: readonly string[] | null): void;
    // 去“Python 算子”页看这个脚本。
    onOpenScript(name: string): void;
    // 流程文件还不在：file 是流程页给的空流程，第一次保存用 If-None-Match: * 新建文件，以后照常保存。
    creating: boolean;
}

// 历史里的一步：流程内容和每个节点 ID 对应的唯一身份号（改名、删除重建都会换新号，用于核对试跑结果）。
interface Snapshot {
    content: Json;
    tokens: ReadonlyMap<string, number>;
}

// 一次编辑：original 是开始改时的内容（自动排的位置已经写进去），history 里是每一步改完的内容和节点身份。
interface Session {
    original: Json;
    history: History<Snapshot>;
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
    const {
        station,
        file,
        graph,
        operators,
        cameras,
        renames,
        locks,
        runState,
        stationFileKey,
        welcomeCount,
        reloading = false,
        canEdit,
        isAdmin = false,
        authPaused = false,
        onRelogin,
        creating,
    } = props;
    // 编辑期间工位文件变更后重读的最新共用名单、核对状态和改绑状态；草稿保留不动。
    const [sharedWith, setSharedWith] = useState<readonly string[]>(file.shared_with);
    const [checkingConfig, setCheckingConfig] = useState(false);
    const [configError, setConfigError] = useState<string | null>(null);
    const [rebound, setRebound] = useState(false);
    const current = flowLockOf(locks, file.path);
    const { edit, error, start, finish } = useFlowLock(
        station,
        current,
        checkingConfig || configError !== null || rebound,
        authPaused,
    );
    const [session, setSession] = useState<Session | null>(null);
    const nextNodeToken = useRef(1);
    const [notice, setNotice] = useState<string | null>(null);
    const [confirmFinish, setConfirmFinish] = useState(false);
    // 管理员点击“强制解锁”时记下当时那把锁的快照（含编号），确认后按该编号发 DELETE。
    const [confirmBreak, setConfirmBreak] = useState<LockInfo | null>(null);
    const [breaking, setBreaking] = useState(false);
    const [breakError, setBreakError] = useState<string | null>(null);
    // 画布上选中的节点，参数面板显示只选了一个时的那个。
    const [selected, setSelected] = useState<ReadonlySet<string>>(new Set());
    // 这次编辑里保存过以后文件的版本，下次保存的 If-Match 用它；没保存过时用读到的 file.revision，
    // 新建的流程没保存过时为 null（新建文件）。
    const [savedRevision, setSavedRevision] = useState<string | null>(null);
    const [saving, setSaving] = useState(false);
    const [saveError, setSaveError] = useState<SaveError | null>(null);
    // 做好了的事（保存好了、输入改好了），绿字显示，再改就收起来。
    const [saved, setSaved] = useState<string | null>(null);
    // 共用的流程：保存前确认。
    const [confirmSave, setConfirmSave] = useState(false);
    // 点了保存（按钮或 Ctrl+S）：先让输入框里填的写进流程，下一次渲染再保存。force：查出问题也保存（让服务查）。
    const [saveAsked, setSaveAsked] = useState<"check" | "force" | null>(null);
    // 点保存时查出了问题：列出来（改着的时候跟着更新），改好再保存。
    const [checked, setChecked] = useState(false);
    // 开着试跑面板；最近一次试跑的结果（带当时各节点的身份快照）和加载出错的节点（和保存出错分开记）。
    // 从记录页进来先用当前文件试跑。只有点“编辑”才申请锁、创建草稿。
    const [tryOpen, setTryOpen] = useState(props.recordId !== undefined && !creating);
    const trialFile =
        props.recordId !== undefined && canEdit && !creating ? (file.content as Json) : null;
    const [tryResult, setTryResult] = useState<TryResultSnapshot | null>(null);
    const [tryFailedNode, setTryFailedNode] = useState<string | null>(null);
    // 教字模：点了哪个节点的“教字模…”、存进哪个字模文件（null 是新建）。试跑面板里选好了图才打开对话框。
    const [teaching, setTeaching] = useState<{ node: string; font: string | null } | null>(null);
    const [tryImage, setTryImage] = useState<TryImage | null>(null);
    const [tryRerun, setTryRerun] = useState(0);
    const canvas = useRef<CanvasHandle>(null);

    const blockers = useMemo(() => editProblems(file.content), [file.content]);
    const content = session?.history.present.content ?? null;
    const trialContent = content ?? trialFile;
    const shown = useMemo(
        () => (content === null ? graph : graphOf(content, operators)),
        [content, graph, operators],
    );
    const editable = edit.state === "held" && session !== null && !rebound && !authPaused;
    const dirty = session !== null && session.history.present.content !== session.original;
    const otherHolder = edit.state === "off" || edit.state === "acquiring" ? current : null;
    // 别人正锁着这个流程文件、当前用户是管理员、未在锁定中且未改绑/暂停认证时，显示“强制解锁”。
    const breakTarget =
        isAdmin &&
        !authPaused &&
        !rebound &&
        edit.state !== "acquiring" &&
        current !== null &&
        (edit.state !== "held" || !sameLock(current, edit.lock))
            ? current
            : null;

    const editing = session !== null;
    const [invalidDrafts, setInvalidDrafts] = useState(0);
    const [pendingDrafts, setPendingDrafts] = useState(0);
    const onInvalidChange = useCallback((delta: 1 | -1) => setInvalidDrafts((n) => n + delta), []);
    const onPendingChange = useCallback((delta: 1 | -1) => setPendingDrafts((n) => n + delta), []);
    const runUnknown = runState === null;
    const running = runState !== null && runState !== "stopped";
    const runNote = authPaused
        ? AUTH_PAUSED_NOTE
        : runUnknown
          ? CONNECTING_NOTE
          : running
            ? RUNNING_NOTE
            : invalidDrafts > 0
              ? "节点 ID 或参数填写有误。请改正或按 Esc 还原，再保存或试跑。"
              : null;
    // 不能试跑的原因。
    const tryNote = authPaused
        ? AUTH_PAUSED_NOTE
        : rebound
          ? "这个工位改用别的流程文件了，不能继续按原草稿试跑。"
          : checkingConfig
            ? "工位文件刚变，正在重新核对流程路径，请稍后再试跑。"
            : configError !== null
              ? "暂时没法核对这个工位的流程路径，核对通过后再试跑。"
              : runNote;
    const canSave =
        editable && dirty && !saving && !checkingConfig && configError === null && runNote === null;
    const problems = useMemo(
        () => (content === null ? [] : flowProblems(content, shown, operators)),
        [content, shown, operators],
    );
    const warningContent =
        content ??
        (typeof file.content === "object" && file.content !== null && !Array.isArray(file.content)
            ? (file.content as Json)
            : null);
    const warnings = useMemo(
        () => (warningContent === null ? [] : flowWarnings(warningContent, shown)),
        [warningContent, shown],
    );

    // 流程的输入和工位的相机对不上时要怎么改；共用这个流程、相机又不一样的工位（改了也存不上）。
    const ownCameras = cameras.get(station) ?? [];
    const mismatch = creating ? null : inputChanges(content ?? file.content, ownCameras, renames);
    const conflicts = sharedWith.filter((id) => {
        const names = cameras.get(id) ?? [];
        return names.length !== ownCameras.length || names.some((n) => !ownCameras.includes(n));
    });

    // 回调可能每次渲染都是新的：放在 ref 里，只在变了、离开时通知。
    const report = useRef(props);
    report.current = props;
    const sharedRef = useRef<readonly string[]>(sharedWith);
    sharedRef.current = sharedWith;
    const confirmSaveRef = useRef(confirmSave);
    confirmSaveRef.current = confirmSave;
    const reboundRef = useRef(rebound);
    reboundRef.current = rebound;
    const authPausedRef = useRef(authPaused);
    authPausedRef.current = authPaused;

    // 没在改时，直接用最新读到的共用名单，清掉上次改绑/核对状态。
    useEffect(() => {
        if (editing) return;
        setSharedWith(file.shared_with);
        setCheckingConfig(false);
        setConfigError(null);
        setRebound(false);
    }, [editing, file.shared_with]);

    // 编辑中收到工位文件变更或手动重新核对：保留草稿，只重读这个工位的流程路径和共用名单。
    // 共用名单变了：撤销旧确认并更新名单；确认路径变了才置 rebound（只读、停续期、停解锁、禁保存）；
    // 工位文件有错、工位暂时不在或网络/服务报错归为“暂时核对不了”（停续期、停解锁、禁保存，改好或点“重新核对”后恢复）。
    const seenStationFileKey = useRef(stationFileKey);
    const configReads = useRef(0);
    const verifyStationConfig = useCallback(() => {
        if (reboundRef.current || authPausedRef.current) return;
        setCheckingConfig(true);
        const n = ++configReads.current;
        void (async () => {
            let nextPath: string;
            let nextShared: string[];
            try {
                const fresh = await api.flow(station);
                nextPath = fresh.path;
                nextShared = fresh.shared_with;
            } catch (e) {
                if (n !== configReads.current) return;
                const missing = missingFlowMeta(e);
                if (missing !== null) {
                    nextPath = missing.path;
                    nextShared = missing.shared_with;
                } else {
                    setCheckingConfig(false);
                    setConfirmSave(false);
                    if (e instanceof ApiError && e.reason === "station_file_invalid") {
                        setConfigError(
                            "工位文件有错，暂时没法核对流程路径和共用工位，已暂停续期和保存（改动还留着）。改好工位文件后会自动再核对，也可以点“重新核对”。",
                        );
                    } else if (e instanceof ApiError && e.reason === "station_not_found") {
                        setConfigError(
                            "工位文件里暂时找不到这个工位，已暂停续期和保存（改动还留着）。恢复后会自动再核对，也可以点“重新核对”或“完成”。",
                        );
                    } else {
                        setConfigError(
                            `工位文件变了，重新核对流程路径和共用工位出错（已暂停续期和保存，改动还留着）：${
                                e instanceof ApiError ? describeError(e) : String(e)
                            }`,
                        );
                    }
                    return;
                }
            }
            if (n !== configReads.current) return;
            setCheckingConfig(false);
            setConfigError(null);
            if (nextPath !== file.path) {
                setRebound(true);
                setConfirmSave(false);
                return;
            }
            const prevShared = sharedRef.current;
            const sharedChanged =
                prevShared.length !== nextShared.length ||
                prevShared.some((id, i) => id !== nextShared[i]);
            if (sharedChanged) {
                setSharedWith(nextShared);
                report.current.onSharedWithChange(nextShared);
                if (confirmSaveRef.current) {
                    setConfirmSave(false);
                    setNotice("共用这个流程文件的工位变了，请重新确认后再保存。");
                }
            }
        })();
    }, [station, file.path]);

    useLayoutEffect(() => {
        if (stationFileKey === seenStationFileKey.current) return;
        seenStationFileKey.current = stationFileKey;
        if (!editing || reboundRef.current) return;
        verifyStationConfig();
    }, [stationFileKey, editing, verifyStationConfig]);

    // 登录失效时关掉共用保存确认框；同账号重新登录后核对一次路径和共用名单（断线期间可能变过）。
    const wasAuthPaused = useRef(authPaused);
    useEffect(() => {
        const prev = wasAuthPaused.current;
        wasAuthPaused.current = authPaused;
        if (authPaused) {
            setConfirmSave(false);
            setConfirmBreak(null);
            return;
        }
        if (prev && editing && !reboundRef.current) verifyStationConfig();
    }, [authPaused, editing, verifyStationConfig]);

    useEffect(() => {
        setBreakError(null);
    }, [breakTarget?.id]);

    async function breakLock(target: LockInfo) {
        setConfirmBreak(null);
        setBreaking(true);
        setBreakError(null);
        try {
            await api.unlockFlow(station, target.id);
        } catch (e) {
            if (e instanceof ApiError && isTokenRejected(e)) return;
            setBreakError(`强制解锁失败：${e instanceof ApiError ? describeError(e) : String(e)}`);
        } finally {
            setBreaking(false);
        }
    }

    useEffect(() => report.current.onDirtyChange(dirty), [dirty]);
    useEffect(() => report.current.onEditingChange(editing), [editing]);
    useEffect(
        () => () => {
            configReads.current++;
            report.current.onDirtyChange(false);
            report.current.onEditingChange(false);
        },
        [],
    );
    useLeaveWarning(dirty);

    // 锁上开始改。没锁上时返回 false。
    async function begin(): Promise<boolean> {
        if (!(await start())) return false;
        if (session !== null) return true;
        // 先把自动排的位置写进内容：不然挪一个节点、连一条线，没写位置的节点会跟着重排。
        const base = setPositions(file.content as Json, placeNodes(graph), true);
        const tokens = new Map<string, number>();
        for (const id of nodeIds(base)) tokens.set(id, nextNodeToken.current++);
        setSession({ original: base, history: startHistory({ content: base, tokens }) });
        return true;
    }

    // 流程的输入改成和相机一样，没在改时先锁上。改的是草稿，能撤销，还要点保存。
    async function matchCameras() {
        if (session === null && !(await begin())) return;
        apply((c) => {
            const changes = inputChanges(c, ownCameras, renames);
            if (changes === null) return c;
            const next = applyInputChanges(c, ownCameras, changes);
            return setPositions(next, newInputPositions(graphOf(next, operators), changes.added));
        });
        setSaved("流程的输入改好了。看看连线对不对，再点“保存”。");
    }

    async function end() {
        configReads.current++;
        const finishing = finish();
        setConfirmFinish(false);
        setConfirmSave(false);
        setSession(null);
        setNotice(null);
        setSelected(new Set());
        setSaveError(null);
        setSaved(null);
        setSavedRevision(null);
        setChecked(false);
        setCheckingConfig(false);
        setConfigError(null);
        setRebound(false);
        report.current.onSharedWithChange(null);
        setTryOpen(false);
        setTryResult(null);
        setTryFailedNode(null);
        setTeaching(null);
        await finishing;
    }

    async function save() {
        setConfirmSave(false);
        if (!canSave || content === null || rebound) return;
        const sending = content;
        setSaving(true);
        setSaveError(null);
        setSaved(null);
        setNotice(null);
        try {
            const revision = savedRevision ?? (creating ? null : file.revision);
            const r =
                revision === null
                    ? await api.createFlow(station, sending)
                    : await api.saveFlow(station, sending, revision);
            setSavedRevision(r.revision);
            // 存进去的就是没改动时的样子；保存期间又改了的还算没保存。
            setSession((s) => s && { ...s, original: sending });
            setSaved(
                revision === null
                    ? "保存好了，流程文件建好了。"
                    : r.backup === null
                      ? "保存好了。"
                      : `保存好了，原来的文件备份在 ${r.backup}。`,
            );
            report.current.onSaved();
        } catch (e) {
            if (e instanceof ApiError && isTokenRejected(e)) return;
            const error = saveErrorOf(e);
            setSaveError(error);
            if (saveNeedsReload(e)) report.current.onNeedsReload();
            if (error.node !== null) setSelected(new Set([error.node]));
        } finally {
            setSaving(false);
        }
    }

    // 输入框里填了还没写进流程的，离开输入框时写进去（ParamPanel 在 blur 时写），下一次渲染再保存。
    function askSave(force = false) {
        if (document.activeElement instanceof HTMLElement) document.activeElement.blur();
        setSaveAsked(force ? "force" : "check");
    }

    useEffect(() => {
        if (saveAsked === null) return;
        setSaveAsked(null);
        if (!canSave) return;
        if (saveAsked === "check" && problems.length > 0) {
            // 上一次保存时服务说的问题不再显示，免得和这次列出来的混在一起。
            setSaveError(null);
            setChecked(true);
            return;
        }
        setChecked(false);
        if (sharedWith.length > 0) setConfirmSave(true);
        else void save();
        // save 每次渲染都是新的；只在点了保存以后的这次渲染里调用。
    }, [saveAsked]);

    // 列出来的问题都改好了：收起列表，下次点保存再查。
    useEffect(() => {
        if (checked && problems.length === 0) setChecked(false);
    }, [checked, problems.length]);

    // 选中查出问题的节点，挪到画布中间。
    function reveal(node: string) {
        setSelected(new Set([node]));
        canvas.current?.reveal(node);
    }

    const apply = useCallback(
        (
            change: (content: Json) => Json,
            updateTokens?: (tokens: ReadonlyMap<string, number>) => ReadonlyMap<string, number>,
            mergeKey?: string,
        ) => {
            setNotice(null);
            setSaved(null);
            setSession((s) => {
                if (s === null) return s;
                const nextContent = change(s.history.present.content);
                if (nextContent === s.history.present.content) return s;
                const nextTokens = updateTokens
                    ? updateTokens(s.history.present.tokens)
                    : s.history.present.tokens;
                return {
                    ...s,
                    history: record(
                        s.history,
                        { content: nextContent, tokens: nextTokens },
                        mergeKey,
                    ),
                };
            });
        },
        [],
    );
    const step = useCallback((f: (h: History<Snapshot>) => History<Snapshot>) => {
        setNotice(null);
        setSaved(null);
        setSession((s) => s && { ...s, history: f(s.history) });
    }, []);

    // 快捷键：Ctrl+S 保存（不让浏览器存网页）；撤销、重做在输入框里时留给输入框；
    // 有模态对话框开着时（放弃改动、共用确认、换工位、放大看图、登录等）不起作用。
    useEffect(() => {
        if (!editable) return;
        function onKey(e: KeyboardEvent) {
            if (document.querySelector("dialog[open]") !== null) return;
            if (!(e.ctrlKey || e.metaKey) || e.altKey) return;
            const key = e.key.toLowerCase();
            if (key === "s" && !e.shiftKey) {
                e.preventDefault();
                askSave();
                return;
            }
            const target = e.target instanceof Element ? e.target : null;
            if (target?.closest("input, textarea, select, [contenteditable]")) return;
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
        const addedId = suggestNodeId(content, op);
        const token = nextNodeToken.current++;
        // 加完选中它，参数面板显示它的参数。ID 和 addNode 按现在的内容起的一样。
        setSelected(new Set([addedId]));
        apply(
            (c) => {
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
            },
            (tokens) => new Map(tokens).set(addedId, token),
        );
    }

    const lastArrowMove = useRef({ ids: "", time: 0, seq: 0 });
    const canvasEdit: CanvasEdit | null = editable
        ? {
              connectionError: (key, target, port) => connectionError(shown, key, target, port),
              onConnect: (key, target, port) => apply((c) => connect(c, key, target, port)),
              onMove: (positions, viaKeyboard) => {
                  let mergeKey: string | undefined;
                  if (viaKeyboard) {
                      const ids = [...positions.keys()].sort().join("\n");
                      const now = Date.now();
                      const prev = lastArrowMove.current;
                      const seq =
                          ids === prev.ids && now - prev.time <= ARROW_MERGE_MS
                              ? prev.seq
                              : prev.seq + 1;
                      lastArrowMove.current = { ids, time: now, seq };
                      mergeKey = `arrow:${seq}`;
                  }
                  apply((c) => setPositions(c, positions), undefined, mergeKey);
              },
              onDelete: (nodes, edges) =>
                  apply(
                      (c) => {
                          let next = removeNodes(c, nodes);
                          for (const e of edges) {
                              if (!nodes.includes(e.target))
                                  next = disconnect(next, e.target, e.port);
                          }
                          return next;
                      },
                      (tokens) => {
                          if (nodes.length === 0) return tokens;
                          const next = new Map(tokens);
                          for (const id of nodes) next.delete(id);
                          return next;
                      },
                  ),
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

    // 当前每个算子节点的身份键（身份号 + 算子名），内容没变时沿用上一次的 Map，减少下游无谓重算。
    const prevNodeKeys = useRef<ReadonlyMap<string, string>>(new Map());
    const nodeKeys = useMemo((): ReadonlyMap<string, string> => {
        const tokens = session?.history.present.tokens;
        const map = new Map<string, string>();
        for (const n of shown.nodes) {
            if (n.kind !== "operator") continue;
            map.set(n.id, `${tokens?.get(n.id) ?? 0}:${n.op}`);
        }
        const stable = reuseNodeKeys(prevNodeKeys.current, map);
        prevNodeKeys.current = stable;
        return stable;
    }, [shown, session]);

    const nodeResults = useMemo(() => {
        if (tryResult === null) return null;
        const matched = filterTryNodes(tryResult.result.nodes, tryResult.nodeKeys, nodeKeys);
        return new Map(matched.map((n) => [n.id, n]));
    }, [tryResult, nodeKeys]);

    // 保存出错和试跑加载出错分开记，画布上都要标红。
    const failedNodes = useMemo((): ReadonlySet<string> => {
        const set = new Set<string>();
        if (saveError?.node != null) set.add(saveError.node);
        if (tryFailedNode !== null) set.add(tryFailedNode);
        return set;
    }, [saveError, tryFailedNode]);

    // 参数面板显示的节点：选中的里面还在的只有一个时是它。
    const selectedViews = shown.nodes.filter((n) => selected.has(n.id));
    const pickedCount = selectedViews.length;
    const picked = pickedCount === 1 ? (selectedViews[0] ?? null) : null;

    // 正在教字模的节点；选了别的节点、不能改了（要重新登录、锁丢了）时不算，对话框跟着关掉。
    const teachNode =
        teaching !== null && teaching.node === picked?.id && editable ? teaching : null;

    // 字模存好了：节点指过去（本来就是它时不算改动），再试跑一次看效果。
    function onTaught(node: string, font: FontInfo) {
        const dir = parentDir(file.path);
        const now = content === null ? undefined : writtenParams(content, node).font_path;
        if (fileAt([font], dir, now) === undefined) {
            apply((c) => setParam(c, node, "font_path", relativePath(dir, font.path)));
        }
        setTeaching(null);
        setTryRerun((n) => n + 1);
    }

    let status = "";
    if (authPaused) {
        status = AUTH_PAUSED_STATUS;
    } else if (rebound) {
        status =
            "这个工位改用别的流程文件了，现在只能看。改动还留着，点“完成”后重新读入新的流程文件。";
    } else if (edit.state === "held") {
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
    } else if (creating) {
        status = "这个工位的流程文件还不存在。点“新建流程”从空流程开始改，保存时才建文件。";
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
                            edit.state === "acquiring" ||
                            reloading
                        }
                        title={canEdit ? undefined : "用工程师账号登录以后才能改"}
                        onClick={() => void begin()}
                        data-testid="flow-edit"
                    >
                        {edit.state === "acquiring" ? "正在锁定…" : creating ? "新建流程" : "编辑"}
                    </button>
                )}
                {authPaused && onRelogin !== undefined && (
                    <button
                        type="button"
                        className="primary"
                        onClick={onRelogin}
                        data-testid="flow-relogin"
                    >
                        重新登录
                    </button>
                )}
                {edit.state === "lost" && !rebound && !authPaused && (
                    <button
                        type="button"
                        className="primary"
                        disabled={checkingConfig || configError !== null || !canEdit}
                        onClick={() => void start()}
                        data-testid="flow-relock"
                    >
                        重新锁上
                    </button>
                )}
                {!session && !creating && (
                    <button
                        type="button"
                        aria-pressed={tryOpen}
                        onClick={() => {
                            setTryOpen(!tryOpen);
                            setTryResult(null);
                            setTryFailedNode(null);
                        }}
                    >
                        {trialFile ? "试跑面板" : "重跑结果"}
                    </button>
                )}
                {session !== null && (edit.state === "held" || edit.state === "lost") && (
                    <>
                        <button
                            type="button"
                            className="primary"
                            disabled={!canSave}
                            title={runNote ?? "Ctrl+S"}
                            onClick={() => askSave()}
                            data-testid="flow-save"
                        >
                            {saving ? "正在保存…" : "保存"}
                        </button>
                        <button
                            type="button"
                            disabled={saving}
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
                        <button
                            type="button"
                            aria-pressed={tryOpen}
                            title="选一张图，用正在改的流程跑一次看看"
                            onClick={() => {
                                if (tryOpen) {
                                    setTryResult(null);
                                    setTryFailedNode(null);
                                    setTeaching(null);
                                }
                                setTryOpen(!tryOpen);
                            }}
                            data-testid="flow-try-toggle"
                        >
                            试跑面板
                        </button>
                    </>
                )}
                <span
                    className={
                        authPaused || rebound || edit.state === "lost"
                            ? "flow-lock-status lost"
                            : "flow-lock-status"
                    }
                    role="status"
                    data-testid="flow-lock-status"
                >
                    {status}
                </span>
                {breakTarget !== null && (
                    <button
                        type="button"
                        disabled={breaking || checkingConfig || configError !== null}
                        onClick={() => {
                            setBreakError(null);
                            setConfirmBreak(breakTarget);
                        }}
                        data-testid="flow-break-lock"
                    >
                        {breaking ? "正在解锁…" : "强制解锁"}
                    </button>
                )}
                {(error ?? breakError) !== null && (
                    <span className="error" role="alert" data-testid="flow-lock-error">
                        {error ?? breakError}
                    </span>
                )}
                {notice !== null && (
                    <span className="flow-edit-notice" role="alert" data-testid="flow-edit-notice">
                        {notice}
                    </span>
                )}
                {saved !== null && (
                    <span className="flow-saved" role="status" data-testid="flow-saved">
                        {saved}
                    </span>
                )}
            </div>
            {/* 单独一行：放在上面一行里时，状态的字变长变短会让它换行，画布跟着上下跳。 */}
            {session !== null && runNote !== null && (
                <p className="flow-run-note" role="status" data-testid="flow-run-note">
                    {runNote}
                </p>
            )}
            {mismatch !== null && (
                <div className="flow-mismatch" role="status" data-testid="flow-mismatch">
                    <p>
                        流程的图像输入和工位的相机对不上，改好才能运行。要改的是：
                        {changesText(mismatch)}。
                        {conflicts.length > 0 &&
                            `工位 ${conflicts.join("、")} 也用这个流程，相机却不一样，改了存不上：` +
                                "先把它们的相机配成一样，或者在工位文件里让它们各用各的流程文件。"}
                    </p>
                    {canEdit && conflicts.length === 0 && blockers.length === 0 && (
                        <button
                            type="button"
                            disabled={
                                session !== null
                                    ? !editable
                                    : otherHolder !== null ||
                                      edit.state === "acquiring" ||
                                      reloading ||
                                      authPaused
                            }
                            onClick={() => void matchCameras()}
                            data-testid="flow-match-cameras"
                        >
                            改成和相机一样
                        </button>
                    )}
                </div>
            )}
            {warnings.length > 0 && (
                <ul className="flow-warnings" role="status" data-testid="flow-warnings">
                    {warnings.map((w, i) => (
                        <li key={i}>{w.text}</li>
                    ))}
                </ul>
            )}
            {configError !== null && (
                <div className="flow-save-error" role="alert" data-testid="flow-config-error">
                    <p>{configError}</p>
                    <button
                        type="button"
                        disabled={checkingConfig || authPaused}
                        onClick={verifyStationConfig}
                        data-testid="flow-config-recheck"
                    >
                        {checkingConfig ? "正在核对…" : "重新核对"}
                    </button>
                </div>
            )}
            {saveError !== null && (
                <div className="flow-save-error" role="alert" data-testid="flow-save-error">
                    <p>{saveError.text}</p>
                    {saveError.detail !== null && <code>{saveError.detail}</code>}
                </div>
            )}
            {checked && problems.length > 0 && (
                <div className="flow-check" role="alert" data-testid="flow-check">
                    <p>
                        有 {problems.length}{" "}
                        个问题，服务加载不了这个流程，改好再保存（点一项选中那个节点）：
                    </p>
                    <ul>
                        {problems.map((p, i) => {
                            const node = p.node;
                            return (
                                <li key={i}>
                                    {node === null ? (
                                        p.text
                                    ) : (
                                        <button
                                            type="button"
                                            className="link"
                                            onClick={() => reveal(node)}
                                        >
                                            {p.text}
                                        </button>
                                    )}
                                </li>
                            );
                        })}
                    </ul>
                    <button
                        type="button"
                        disabled={!canSave}
                        title="界面上的检查可能和服务的不一样时用：服务会再查一遍，不对的照样不保存"
                        onClick={() => askSave(true)}
                        data-testid="flow-save-anyway"
                    >
                        仍然保存
                    </button>
                </div>
            )}
            <div className={tryOpen ? "flow-work trying" : "flow-work"}>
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
                    {/* 文件变了、开始改或改完（多了、少了算子列表）、开关试跑面板（画布变宽变窄）就重新挂载，适应窗口。 */}
                    <FlowCanvas
                        key={`${file.revision}\n${session !== null}\n${tryOpen}`}
                        ref={canvas}
                        graph={shown}
                        edit={canvasEdit}
                        selected={selected}
                        failed={failedNodes}
                        results={nodeResults}
                    />
                </div>
                {!trialContent && tryOpen && (
                    <section className="try-panel" aria-label="重跑结果">
                        <ReplayPanel
                            station={station}
                            review={canEdit}
                            blocked={runNote !== null}
                        />
                    </section>
                )}
                {trialContent && tryOpen && (
                    <TryPanel
                        inputs={ownCameras}
                        selectedNode={picked?.id}
                        station={station}
                        recordId={props.recordId}
                        content={trialContent}
                        nodeKeys={nodeKeys}
                        runNote={tryNote}
                        running={running}
                        authPaused={authPaused}
                        hasDraft={pendingDrafts > 0}
                        welcomeCount={welcomeCount}
                        onResult={setTryResult}
                        onFailedNode={setTryFailedNode}
                        onSelectNode={reveal}
                        onImage={setTryImage}
                        rerun={tryRerun}
                    />
                )}
                {session !== null && content !== null && (
                    <ParamPanel
                        key={picked?.id ?? ""}
                        node={picked}
                        count={pickedCount}
                        onInvalidChange={onInvalidChange}
                        onPendingChange={onPendingChange}
                        info={picked === null ? undefined : operators.get(picked.op)}
                        content={content}
                        editable={editable}
                        flowDir={parentDir(file.path)}
                        teach={{
                            blocked: tryNote,
                            waiting: teachNode !== null && tryImage === null,
                            start: (font) => {
                                if (picked === null) return;
                                setTeaching({ node: picked.id, font: font?.name ?? null });
                                setTryOpen(true);
                            },
                        }}
                        onOpenScript={props.onOpenScript}
                        onSet={(name, value) => {
                            if (picked !== null) apply((c) => setParam(c, picked.id, name, value));
                        }}
                        onReset={(name) => {
                            if (picked !== null) apply((c) => resetParam(c, picked.id, name));
                        }}
                        result={picked === null ? null : (nodeResults?.get(picked.id) ?? null)}
                        partId={{
                            options: textOutputs(shown),
                            from: partIdFrom(content),
                            editable,
                            onChange: (key) => apply((c) => setPartIdFrom(c, key)),
                        }}
                        onRename={(to) => {
                            if (picked === null) return;
                            const from = picked.id;
                            const token = nextNodeToken.current++;
                            apply(
                                (c) => renameNode(c, from, to),
                                (tokens) => {
                                    const next = new Map(tokens);
                                    next.delete(from);
                                    next.set(to, token);
                                    return next;
                                },
                            );
                            // 改名后还选着它，参数面板接着显示它。
                            setSelected(new Set([to]));
                        }}
                    />
                )}
            </div>
            {teachNode !== null && tryImage !== null && content !== null && (
                <TeachFontDialog
                    station={station}
                    content={content}
                    nodeId={teachNode.node}
                    image={tryImage}
                    current={teachNode.font}
                    onSaved={(font) => onTaught(teachNode.node, font)}
                    onCancel={() => setTeaching(null)}
                />
            )}
            {confirmSave && (
                <ConfirmDialog
                    title="保存共用的流程"
                    message={`工位 ${sharedWith.join("、")} 也用这个流程文件，保存以后${
                        sharedWith.length > 1 ? "这些工位" : "这个工位"
                    }的流程也跟着变。`}
                    confirmText="保存"
                    onConfirm={() => void save()}
                    onCancel={() => setConfirmSave(false)}
                />
            )}
            {confirmFinish && (
                <ConfirmDialog
                    title="放弃改动"
                    message="有改动还没保存，点“完成”会丢掉这些改动。"
                    confirmText="丢掉改动"
                    onConfirm={() => void end()}
                    onCancel={() => setConfirmFinish(false)}
                />
            )}
            {confirmBreak !== null && (
                <ConfirmDialog
                    title="强制解锁"
                    message={`解开 ${confirmBreak.user} 的锁？对方没保存的改动将保存不了，对方那边会变成只读。`}
                    confirmText="强制解锁"
                    onConfirm={() => void breakLock(confirmBreak)}
                    onCancel={() => setConfirmBreak(null)}
                />
            )}
        </>
    );
}
