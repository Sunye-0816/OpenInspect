// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程页：选工位，读工位文件（有哪些工位）、注册表和这个工位的流程，画成流程图（FlowEditor，在那里改）。
// 流程和别的工位共用时写明；流程文件不在、不是合法的 JSON、工位文件有错时说明原因。流程文件不在时工程师
// 可以新建：给一个空流程（输入按工位的相机），第一次保存时建文件。有没保存的改动时换工位先确认。别人改了
// 工位文件或流程（config_changed）、自己保存过时重新读；正在改时先不读，改完再读。工位的相机和拍照方式也在
// 这里选，存在工位文件里（CameraDialog、CaptureDialog），曝光也在这里调（ExposureDialog）。

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { FlowFileInfo, LockInfo, OperatorInfo, RunStateName, StationRun } from "../api/types";
import { editProblems } from "../flow/edit";
import { cameraInputs, newFlowContent, parseFlow, stationIds } from "../flow/flowFile";
import { buildGraph } from "../flow/graph";
import { cameraRefOf } from "../cameraChoice";
import { CAPTURE_TEXT, captureOf } from "../captureMode";
import type { CameraRename } from "../flow/matchCameras";
import { type MissingFlowMeta, missingFlowMeta } from "../flow/saveErrors";
import { cameraOf } from "../stationCamera";
import { CameraDialog } from "./CameraDialog";
import { CaptureDialog } from "./CaptureDialog";
import { ConfirmDialog } from "./ConfirmDialog";
import { ExposureDialog } from "./ExposureDialog";
import { FlowEditor } from "./FlowEditor";

const NO_RENAMES: readonly CameraRename[] = [];

interface Props {
    // 选中的工位；null 或者工位文件里没有时用第一个。
    station: string | null;
    recordId?: number;
    onStation(id: string): void;
    // 变了就重新读工位文件和流程（收到 config_changed：有人改了文件）；正在改时等改完再读。
    reloadKey: number;
    // 工位文件变更次数（config_changed what="station_file"），编辑中据此重读路径和共用名单。
    stationFileKey: number;
    // 收到 welcome（含重连）的次数，试跑面板据此核对留帧。
    welcomeCount: number;
    // 变了就重新读注册表：存了、删了 Python 算子。
    registryKey: number;
    // 去“Python 算子”页看这个脚本。
    onOpenScript(name: string): void;
    // 服务上现在的锁（WebSocket 推来的）。
    locks: readonly LockInfo[];
    // 运行状态（WebSocket 推来的）；还不知道时为 null。
    runState: RunStateName | null;
    runs?: StationRun[]; // 每个工位的运行情况，还不知道时没有
    // 工程师、管理员才能改；管理员能强制解开别人的锁。
    canEdit: boolean;
    isAdmin?: boolean;
    // 登录已失效且暂存了未保存草稿，等待重新登录（只读、停发请求）。
    authPaused?: boolean;
    onRelogin?: () => void;
    // 有没有没保存的改动（离开流程页时要确认）。
    onDirtyChange(dirty: boolean): void;
}

// problem：工位文件有错（服务这时不给读流程）。content：工位文件的内容，新建流程时按它找相机。
type Stations =
    | { state: "loading" }
    | { state: "failed"; message: string }
    | { state: "ready"; ids: string[]; problem: string | null; content: unknown; revision: string };

type FlowLoad =
    | { state: "loading" }
    | { state: "failed"; message: string; missing: MissingFlowMeta | null }
    | { state: "ready"; file: FlowFileInfo };

function errorText(e: unknown): string {
    return e instanceof ApiError ? describeError(e) : String(e);
}

function fileName(path: string): string {
    return path.split(/[\\/]/).pop() ?? path;
}

export function FlowView(props: Props) {
    const {
        station,
        onStation,
        reloadKey,
        stationFileKey,
        welcomeCount,
        locks,
        runState,
        canEdit,
        isAdmin = false,
        authPaused = false,
        onRelogin,
        onDirtyChange,
    } = props;
    const [dirty, setDirty] = useState(false);
    // 有没保存的改动时要换去的工位，等确认。
    const [switchTo, setSwitchTo] = useState<string | null>(null);
    const [captureOpen, setCaptureOpen] = useState(false);
    const [cameraOpen, setCameraOpen] = useState(false);
    const [exposureOpen, setExposureOpen] = useState(false);
    const reportDirty = useCallback(
        (d: boolean) => {
            setDirty(d);
            onDirtyChange(d);
        },
        [onDirtyChange],
    );
    // 正在改（FlowEditor 报的）；要重新读但正在改，先记着。loads 加一就重新读工位文件和流程。
    const [editing, setEditing] = useState(false);
    const [stale, setStale] = useState(false);
    const staleRef = useRef(false);
    staleRef.current = stale;
    const [loads, setLoads] = useState(0);
    const markStale = useCallback(() => {
        staleRef.current = true;
        setStale(true);
    }, []);
    const handleEditingChange = useCallback((isEditing: boolean) => {
        setEditing(isEditing);
        if (!isEditing && staleRef.current) {
            staleRef.current = false;
            setStale(false);
            setFlow({ state: "loading" });
            setLoads((n) => n + 1);
        }
    }, []);
    const seenReloadKey = useRef(reloadKey);
    useEffect(() => {
        if (reloadKey === seenReloadKey.current) return;
        seenReloadKey.current = reloadKey;
        markStale();
    }, [reloadKey, markStale]);
    useEffect(() => {
        if (!stale || editing) return;
        staleRef.current = false;
        setStale(false);
        setLoads((n) => n + 1);
    }, [stale, editing]);
    // 编辑期间工位文件变更重读到的最新共用名单；未变或非编辑时为 null（直接用 file.shared_with）。
    const [liveSharedWith, setLiveSharedWith] = useState<readonly string[] | null>(null);
    const [operators, setOperators] = useState<ReadonlyMap<string, OperatorInfo> | null>(null);
    const [registryError, setRegistryError] = useState<string | null>(null);
    const [stations, setStations] = useState<Stations>({ state: "loading" });
    const [flow, setFlow] = useState<FlowLoad>({ state: "loading" });

    // 注册表里只有 Python 算子会变。
    useEffect(() => {
        let cancelled = false;
        api.registry().then(
            (r) => {
                if (cancelled) return;
                setOperators(new Map(r.operators.map((o) => [o.name, o])));
                setRegistryError(null);
            },
            (e: unknown) => {
                if (!cancelled) setRegistryError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [props.registryKey]);

    useEffect(() => {
        let cancelled = false;
        api.stationFile().then(
            (f) => {
                if (cancelled) return;
                const problem = f.problem?.message ?? null;
                setStations({
                    state: "ready",
                    ids: problem === null ? stationIds(f.content) : [],
                    problem,
                    content: f.content,
                    revision: f.revision,
                });
            },
            (e: unknown) => {
                if (!cancelled) setStations({ state: "failed", message: errorText(e) });
            },
        );
        return () => {
            cancelled = true;
        };
    }, [loads]);

    const ids = stations.state === "ready" ? stations.ids : [];
    // 记录所属工位已移除时先不选中任何工位，不能把旧图交给默认工位试跑。
    const selected =
        station !== null && ids.includes(station)
            ? station
            : props.recordId !== undefined
              ? null
              : (ids[0] ?? null);

    const authPausedRef = useRef(authPaused);
    authPausedRef.current = authPaused;

    useEffect(() => {
        if (selected === null || authPausedRef.current) return;
        let cancelled = false;
        setFlow({ state: "loading" });
        api.flow(selected).then(
            (file) => {
                if (!cancelled) setFlow({ state: "ready", file });
            },
            (e: unknown) => {
                if (!cancelled) {
                    setFlow({
                        state: "failed",
                        message: errorText(e),
                        missing: missingFlowMeta(e),
                    });
                }
            },
        );
        return () => {
            cancelled = true;
        };
    }, [selected, loads]);

    const missing = flow.state === "failed" ? flow.missing : null;
    const stationContent = stations.state === "ready" ? stations.content : null;
    // 流程文件不在时给工程师的空流程（输入按工位的相机），revision 为空：FlowEditor 第一次保存时新建文件。
    const blank = useMemo<FlowFileInfo | null>(
        () =>
            missing === null || selected === null || !canEdit
                ? null
                : {
                      station: selected,
                      path: missing.path,
                      shared_with: missing.shared_with,
                      revision: "",
                      content: newFlowContent(cameraInputs(stationContent, selected)),
                      text: null,
                  },
        [missing, selected, canEdit, stationContent],
    );
    const file = flow.state === "ready" ? flow.file : blank;
    const cameras = useMemo(
        () =>
            new Map(stationIds(stationContent).map((id) => [id, cameraInputs(stationContent, id)])),
        [stationContent],
    );
    // 每个工位在相机窗口里改过、删过哪些相机，流程的输入照着改（matchCameras.ts）。
    const [renames, setRenames] = useState<ReadonlyMap<string, readonly CameraRename[]>>(new Map());
    useEffect(() => {
        setLiveSharedWith(null);
    }, [selected, file]);
    const shownSharedWith = liveSharedWith ?? file?.shared_with ?? [];
    const parsed = useMemo(() => (file?.content == null ? null : parseFlow(file.content)), [file]);
    const editBlockers = useMemo(
        () => (parsed?.ok === true && file !== null ? editProblems(file.content) : []),
        [parsed, file],
    );
    const graph = useMemo(
        () =>
            parsed?.ok === true && operators !== null ? buildGraph(parsed.flow, operators) : null,
        [parsed, operators],
    );

    if (stations.state === "loading") return <p className="placeholder">正在读工位文件…</p>;
    if (stations.state === "failed")
        return <p className="error">读工位文件出错：{stations.message}</p>;
    if (stations.problem !== null) {
        return (
            <p className="error" data-testid="flow-error">
                工位文件有错，先把工位文件改好：{stations.problem}
            </p>
        );
    }
    if (ids.length === 0) return <p className="placeholder">工位文件里没有工位。</p>;

    const stationSelect = (
        <label>
            工位
            <select
                value={selected ?? ""}
                onChange={(e) => (dirty ? setSwitchTo(e.target.value) : onStation(e.target.value))}
                data-testid="flow-station"
            >
                {selected === null && (
                    <option value="" disabled>
                        请选择工位
                    </option>
                )}
                {ids.map((id) => (
                    <option key={id} value={id}>
                        {id}
                    </option>
                ))}
            </select>
        </label>
    );
    if (selected === null)
        return (
            <div className="flow-bar">
                {stationSelect}
                <span className="error">
                    当前工位文件里没有这条记录的工位 {station}，请选择其他工位。
                </span>
            </div>
        );

    const capture = captureOf(stations.content, selected);
    const captureText = `拍照方式：${capture === null ? "没选过" : CAPTURE_TEXT[capture.mode]}`;
    const count = cameraInputs(stations.content, selected).length;
    const cameraText =
        count > 1
            ? "相机：" + count + " 台"
            : `相机：${cameraRefOf(stations.content, selected)?.id ?? "没选过"}`;
    const problems = [
        ...new Set([
            ...(parsed?.ok === true ? parsed.flow.problems : []),
            ...editBlockers,
            ...(graph?.problems ?? []),
        ]),
    ];
    return (
        <section className="flow-view">
            <div className="flow-bar">
                {stationSelect}
                {canEdit ? (
                    <button
                        type="button"
                        disabled={editing || authPaused}
                        title={editing ? "先点“完成”，不改流程了再换拍照方式" : undefined}
                        onClick={() => setCaptureOpen(true)}
                        data-testid="capture-mode"
                    >
                        {captureText}
                    </button>
                ) : (
                    <span data-testid="capture-mode">{captureText}</span>
                )}
                {canEdit ? (
                    <button
                        type="button"
                        className="camera-pick"
                        disabled={editing || authPaused}
                        title={editing ? "先点“完成”，不改流程了再换相机" : cameraText}
                        onClick={() => setCameraOpen(true)}
                        data-testid="camera-pick"
                    >
                        {cameraText}
                    </button>
                ) : (
                    <span className="camera-pick" title={cameraText} data-testid="camera-pick">
                        {cameraText}
                    </span>
                )}
                {canEdit && cameraOf(stations.content, selected) !== null && (
                    <button
                        type="button"
                        disabled={editing || authPaused}
                        title={editing ? "先点“完成”，不改流程了再调曝光" : undefined}
                        onClick={() => setExposureOpen(true)}
                    >
                        调曝光
                    </button>
                )}
                {file !== null && (
                    <>
                        {parsed?.ok === true && parsed.flow.name !== "" && (
                            <span className="flow-name" data-testid="flow-name">
                                {parsed.flow.name}
                            </span>
                        )}
                        <span className="flow-path" title={file.path} data-testid="flow-path">
                            {fileName(file.path)}
                        </span>
                    </>
                )}
            </div>
            {file !== null && shownSharedWith.length > 0 && (
                <p className="flow-note" data-testid="flow-shared">
                    工位 {shownSharedWith.join("、")} 也用这个流程文件，改了会一起变。
                </p>
            )}
            {problems.length > 0 && (
                <ul className="flow-problems" data-testid="flow-problems">
                    {problems.map((p, i) => (
                        <li key={i}>{p}</li>
                    ))}
                </ul>
            )}
            {registryError !== null && <p className="error">读注册表出错：{registryError}</p>}
            {flow.state === "loading" && <p className="placeholder">正在读流程…</p>}
            {/* 工程师看到的是空流程和“新建流程”，在 FlowEditor 里说明。 */}
            {flow.state === "failed" && blank === null && (
                <p className="error" data-testid="flow-error">
                    {flow.missing === null
                        ? `读流程出错：${flow.message}`
                        : `这个工位的流程文件不存在：${flow.missing.path}`}
                </p>
            )}
            {file !== null && file.content == null && (
                <div className="flow-text" data-testid="flow-text">
                    <p className="error">流程文件不是合法的 JSON，下面是原文：</p>
                    <pre>{file.text}</pre>
                </div>
            )}
            {parsed?.ok === false && (
                <p className="error" data-testid="flow-error">
                    {parsed.error}
                </p>
            )}
            {graph !== null && file !== null && operators !== null && (
                <FlowEditor
                    key={`${selected}\n${file.path}`}
                    station={selected}
                    recordId={selected === station ? props.recordId : undefined}
                    file={file}
                    graph={graph}
                    operators={operators}
                    cameras={cameras}
                    renames={renames.get(selected) ?? NO_RENAMES}
                    locks={locks}
                    runState={runState}
                    stationFileKey={stationFileKey}
                    welcomeCount={welcomeCount}
                    reloading={stale}
                    canEdit={canEdit}
                    isAdmin={isAdmin}
                    authPaused={authPaused}
                    onRelogin={onRelogin}
                    onDirtyChange={reportDirty}
                    onEditingChange={handleEditingChange}
                    onSaved={() => {
                        setRenames((all) => new Map(all).set(selected, NO_RENAMES));
                        markStale();
                    }}
                    onNeedsReload={markStale}
                    onSharedWithChange={setLiveSharedWith}
                    onOpenScript={props.onOpenScript}
                    creating={file === blank}
                />
            )}
            {captureOpen && (
                <CaptureDialog
                    pairing={props.runs?.find((s) => s.id === selected)?.pairing}
                    key={stations.revision}
                    station={selected}
                    content={stations.content}
                    revision={stations.revision}
                    runState={runState}
                    onSaved={() => {
                        setCaptureOpen(false);
                        markStale();
                    }}
                    onCancel={() => setCaptureOpen(false)}
                />
            )}
            {cameraOpen && (
                <CameraDialog
                    key={stations.revision}
                    station={selected}
                    content={stations.content}
                    revision={stations.revision}
                    runState={runState}
                    onSaved={(rename) => {
                        if (rename !== undefined)
                            setRenames((all) =>
                                new Map(all).set(selected, [...(all.get(selected) ?? []), rename]),
                            );
                        setCameraOpen(false);
                        markStale();
                    }}
                    onCancel={() => setCameraOpen(false)}
                />
            )}
            {exposureOpen && (
                <ExposureDialog
                    key={stations.revision}
                    station={selected}
                    content={stations.content}
                    revision={stations.revision}
                    runState={runState}
                    onSaved={() => {
                        setExposureOpen(false);
                        markStale();
                    }}
                    onCancel={() => setExposureOpen(false)}
                />
            )}
            {switchTo !== null && (
                <ConfirmDialog
                    title="换工位"
                    message={`有改动还没保存，换到工位 ${switchTo} 会丢掉这些改动。`}
                    confirmText="丢掉改动"
                    onConfirm={() => {
                        setSwitchTo(null);
                        onStation(switchTo);
                    }}
                    onCancel={() => setSwitchTo(null)}
                />
            )}
        </section>
    );
}
