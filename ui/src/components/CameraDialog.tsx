// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 给一个工位选相机（任务 038）：列出找到的网口、USB3 相机，选一台存进工位文件。带着打开时读到的版本，别人改过
// 就存不上。要先停止运行。

import { type FormEvent, type ReactNode, useCallback, useEffect, useId, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { RunError, RunStateName } from "../api/types";
import {
    type CameraRef,
    cameraFeatures,
    cameraIndex,
    inputProblem,
    changeCameras,
    needsTimer,
    cameraRefOf,
    type FoundCamera,
    isCamera,
    isSameCamera,
    isSimulated,
    otherStationUsing,
    withCamera,
} from "../cameraChoice";
import { camerasOf, inputOf } from "../stationCamera";
import "../models.css";
import { saveError, saveStationFile } from "../stationFileSave";
import { ModalDialog } from "./ModalDialog";

interface Props {
    station: string;
    content: unknown; // 工位文件的内容
    revision: string;
    runState: RunStateName | null; // 还不知道时为 null
    onSaved(): void;
    onCancel(): void;
}

// saved：不换，还是工位文件里写的那台。
type Pick = { from: "saved" } | { from: "list"; ref: CameraRef } | { from: "manual" };

type Search =
    { state: "searching" } | { state: "done"; cameras: FoundCamera[]; problems: string[] };

const TRANSPORT_TEXT: Record<string, string> = { gige: "网口", usb3: "USB3", sim: "模拟" };

function whyNot(problem: RunError): string {
    if (problem.code === "Unavailable") {
        return "被别的程序占着。关掉那个程序（例如厂商的相机软件），再点“重新查找”。";
    }
    if (problem.code === "FailedPrecondition") {
        return "驱动或者权限不对，打不开。Windows 上按安装指南第 10 节换成 WinUSB 驱动，再点“重新查找”。";
    }
    return `现在打不开：${problem.message}`;
}

async function findCameras(): Promise<Search> {
    try {
        const { drivers } = await api.cameras();
        const problems = drivers
            .filter((d) => !d.available || d.error !== null)
            .map((d) => `相机驱动 ${d.name} 查找出错：${d.error?.message ?? "驱动不可用"}`);
        if (drivers.length === 0) {
            problems.push("没有相机驱动：重新运行安装程序，勾上“工业相机（网口、USB3）”。");
        }
        const cameras = drivers.flatMap((d) => d.cameras.map((c) => ({ ...c, driver: d.name })));
        return { state: "done", cameras, problems };
    } catch (e) {
        const why = e instanceof ApiError ? describeError(e) : String(e);
        return { state: "done", cameras: [], problems: [`查找相机出错：${why}`] };
    }
}

function Choice(props: {
    label: ReactNode;
    checked: boolean;
    disabled?: boolean;
    onPick(): void;
    children: ReactNode;
}) {
    const id = useId();
    return (
        <div className="camera-choice">
            <label>
                <input
                    type="radio"
                    name="camera"
                    checked={props.checked}
                    disabled={props.disabled}
                    aria-describedby={id}
                    onChange={props.onPick}
                />
                {props.label}
            </label>
            <div id={id} className="camera-about">
                {props.children}
            </div>
        </div>
    );
}

export function CameraDialog({ station, content, revision, runState, onSaved, onCancel }: Props) {
    const list = camerasOf(content, station);
    const [index, setIndex] = useState(0);
    const [name, setName] = useState<string>();
    const [primary, setPrimary] = useState(false);
    const [remove, setRemove] = useState(false);
    const [confirmed, setConfirmed] = useState(false);
    const adding = index === list.length;
    const original = list[index] ? inputOf(list[index]) : "";
    const input = name ?? original;
    const saved = cameraRefOf(content, station, index);
    const [search, setSearch] = useState<Search>({ state: "searching" });
    const [pick, setPick] = useState<Pick>({ from: "saved" });
    const [manual, setManual] = useState("");
    // 没点过时为 null，按换的是什么相机定。
    const [dropFeatures, setDropFeatures] = useState<boolean | null>(null);
    const [busy, setBusy] = useState(false);
    const [error, setError] = useState<string | null>(null);

    const find = useCallback(() => {
        let current = true;
        void findCameras().then((found) => current && setSearch(found));
        return () => {
            current = false;
        };
    }, []);
    useEffect(find, [find]);

    const cameras = search.state === "done" ? search.cameras : [];
    const choose = (next: Pick) => {
        setConfirmed(false);
        setPick(next);
        setError(null);
    };
    function select(i: number) {
        setIndex(i);
        setName(undefined);
        setPrimary(false);
        setRemove(false);
        setManual("");
        setDropFeatures(null);
        choose({ from: "saved" });
    }
    let ref = saved;
    if (pick.from === "list") ref = pick.ref;
    if (pick.from === "manual") {
        const driver = saved?.driver ?? cameras[0]?.driver ?? "acquire.aravis";
        ref = { driver, id: manual.trim() };
    }
    const replacement =
        ref !== null &&
        ref.id !== "" &&
        (saved === null || ref.driver !== saved.driver || ref.id !== saved.id);
    const sameCamera = ref !== null && saved !== null && isSameCamera(ref, saved, cameras);
    const swapWith = ref === null ? null : otherStationUsing(content, station, ref, cameras);
    // 换成另一台时，写给原来那台的参数不一定合适。模拟相机的一定不合适。
    const duplicate = ref && cameraIndex(content, station, ref, cameras);
    const problem = remove
        ? ""
        : inputProblem(list, index, input) ||
          (duplicate !== null && duplicate >= 0 && duplicate !== index
              ? "这个工位已经在用这台相机。"
              : "");
    const changed =
        remove ||
        (!problem &&
            ref !== null &&
            ref.id !== "" &&
            (replacement || primary || input !== original) &&
            (!adding || !swapWith || confirmed));
    const features =
        !remove && replacement && !sameCamera ? cameraFeatures(content, station, index) : [];
    const drop = features.length > 0 && (dropFeatures ?? isSimulated(saved?.id ?? ""));
    const stopped = runState === "stopped";
    const savedListed = saved !== null && cameras.some((c) => isCamera(saved, c));

    async function submit(e: FormEvent) {
        e.preventDefault();
        if (ref === null || !changed) return;
        setBusy(true);
        setError(null);
        try {
            const base =
                !adding && !remove && replacement
                    ? withCamera(content, station, ref, {
                          swapWith,
                          dropFeatures: drop,
                          index,
                          found: cameras,
                      })
                    : content;
            const next = changeCameras(
                base,
                station,
                index,
                input,
                adding
                    ? { kind: "add", ref, takeFrom: swapWith }
                    : remove
                      ? { kind: "remove" }
                      : { kind: "edit", primary },
            );
            await saveStationFile(next, revision);
            onSaved();
        } catch (err) {
            setError(saveError(err));
            setBusy(false);
        }
    }

    const row = (camera: FoundCamera) => {
        const isSaved = saved !== null && isCamera(saved, camera);
        const own: CameraRef = { driver: camera.driver, id: camera.id };
        const user = isSaved ? null : otherStationUsing(content, station, own, cameras);
        const picked = pick.from === "list" && isCamera(pick.ref, camera);
        const facts = [
            camera.address !== "" && `IP ${camera.address}`,
            camera.serial !== "" && `序列号 ${camera.serial}`,
            isSaved && "这个工位在用",
            user !== null && `工位 ${user} 在用`,
        ].filter((fact) => fact !== false);
        return (
            <Choice
                key={`${camera.driver}\n${camera.id}`}
                label={
                    <>
                        <span>{`${camera.vendor} ${camera.model}`.trim() || camera.id}</span>
                        <span className="camera-transport">
                            {TRANSPORT_TEXT[camera.transport] ?? camera.transport}
                        </span>
                    </>
                }
                checked={picked || (isSaved && pick.from === "saved")}
                disabled={camera.problem !== null && !isSaved}
                onPick={() => choose(isSaved ? { from: "saved" } : { from: "list", ref: own })}
            >
                <p>{facts.join("，")}</p>
                {camera.problem !== null && (
                    <p className="error" title={camera.problem.message}>
                        {whyNot(camera.problem)}
                    </p>
                )}
            </Choice>
        );
    };

    return (
        <ModalDialog
            title={`工位 ${station} 用哪台相机`}
            className="camera-dialog"
            onCancel={onCancel}
        >
            <form onSubmit={(e) => void submit(e)}>
                <fieldset className="camera-list" disabled={busy}>
                    <legend>工位相机</legend>
                    {list.map((camera, i) => (
                        <button
                            type="button"
                            title={String(camera.id)}
                            key={i}
                            aria-pressed={index === i}
                            onClick={() => select(i)}
                        >
                            {i === 0 ? "主 · " : ""}
                            {inputOf(camera)} · {String(camera.id)}
                        </button>
                    ))}
                    <button
                        type="button"
                        disabled={list.length >= 8}
                        aria-pressed={adding}
                        onClick={() => select(list.length)}
                    >
                        添加相机
                    </button>
                </fieldset>
                <div className="camera-actions">
                    <label>
                        相机名
                        <input
                            disabled={busy || remove}
                            value={input}
                            placeholder="例如 side"
                            onChange={(e) => setName(e.target.value)}
                        />
                    </label>
                    {!adding && index > 0 && (
                        <label>
                            <input
                                type="checkbox"
                                checked={primary}
                                disabled={busy || remove}
                                onChange={(e) => setPrimary(e.target.checked)}
                            />
                            设为主相机
                        </label>
                    )}
                    {!adding && list.length > 1 && (
                        <label>
                            <input
                                type="checkbox"
                                checked={remove}
                                disabled={busy}
                                onChange={(e) => setRemove(e.target.checked)}
                            />
                            删除这台相机
                        </label>
                    )}
                </div>
                {problem && <p className="error">{problem}</p>}
                {adding && needsTimer(content, station) && (
                    <p className="capture-about">
                        各自连续出图无法配对，保存后改为定时拍照，每 1000 毫秒拍一件。
                    </p>
                )}
                {remove &&
                    list.length === 2 &&
                    Number(list[0]?.software_trigger_interval_ms) > 0 && (
                        <p>只剩一台后恢复连续出图。</p>
                    )}
                {!remove && (
                    <>
                        <div className="camera-search">
                            <span role="status" data-testid="camera-search">
                                {search.state === "searching"
                                    ? "正在查找接着的相机…"
                                    : `找到 ${cameras.length} 台相机`}
                            </span>
                            <button
                                type="button"
                                disabled={busy || search.state === "searching"}
                                onClick={() => {
                                    choose({ from: "saved" });
                                    setSearch({ state: "searching" });
                                    find();
                                }}
                            >
                                重新查找
                            </button>
                        </div>
                        {search.state === "done" &&
                            search.problems.map((problem) => (
                                <p
                                    key={problem}
                                    className="error"
                                    data-testid="camera-search-error"
                                >
                                    {problem}
                                </p>
                            ))}
                        {search.state === "done" && (
                            <fieldset className="camera-choices" aria-label="相机" disabled={busy}>
                                {saved !== null && !savedListed && (
                                    <Choice
                                        label={saved.id}
                                        checked={pick.from === "saved"}
                                        onPick={() => choose({ from: "saved" })}
                                    >
                                        <p>
                                            {isSimulated(saved.id)
                                                ? "这个工位在用。这是模拟相机，没接真相机时看效果用。"
                                                : "这个工位在用，现在没找到。看看相机的电源和线。"}
                                        </p>
                                    </Choice>
                                )}
                                {cameras.map(row)}
                                <Choice
                                    label="自己写"
                                    checked={pick.from === "manual"}
                                    onPick={() => choose({ from: "manual" })}
                                >
                                    <p>相机还没接上，或者在别的网段查不到时，写它的 IP 或编号。</p>
                                    {pick.from === "manual" && (
                                        <input
                                            type="text"
                                            aria-label="相机的 IP 或编号"
                                            autoComplete="off"
                                            spellCheck={false}
                                            placeholder="例如 192.168.1.20"
                                            value={manual}
                                            onChange={(e) => {
                                                setConfirmed(false);
                                                setManual(e.target.value);
                                                setError(null);
                                            }}
                                        />
                                    )}
                                </Choice>
                            </fieldset>
                        )}
                        {search.state === "done" && cameras.length === 0 && (
                            <p className="capture-about" data-testid="camera-none">
                                查不到时，看看相机的电源和线。网口相机要和工控机在同一个网段；USB3
                                相机要插在 USB 3.0 的口上。
                            </p>
                        )}
                        {adding && swapWith && (
                            <label className="camera-drop">
                                <input
                                    type="checkbox"
                                    checked={confirmed}
                                    onChange={(e) => setConfirmed(e.target.checked)}
                                />
                                确认从工位文件中移除整个工位 {swapWith}，它的流程文件留在原处
                            </label>
                        )}
                        {!adding && changed && swapWith !== null && (
                            <p data-testid="camera-swap">
                                这台相机现在是工位 {swapWith} 的，保存后两个工位对调：工位{" "}
                                {swapWith} 改用 {saved?.id}。
                            </p>
                        )}
                        {features.length > 0 && (
                            <>
                                <label className="camera-drop">
                                    <input
                                        type="checkbox"
                                        checked={drop}
                                        disabled={busy}
                                        onChange={(e) => setDropFeatures(e.target.checked)}
                                    />
                                    去掉写给原来那台相机的参数：{features.join("、")}
                                </label>
                                <p className="capture-about">
                                    去掉以后用新相机里存的设置。换同型号的相机时留着；型号不同时去掉，新相机没有这些参数会开不了。
                                </p>
                            </>
                        )}
                    </>
                )}
                {!stopped && (
                    <p className="error" data-testid="camera-running">
                        {runState === null ? "正在连接检测服务。" : "正在运行，先停止再改。"}
                    </p>
                )}
                {error !== null && (
                    <p className="error" role="alert">
                        {error}
                    </p>
                )}
                <div className="actions">
                    <button type="button" onClick={onCancel}>
                        取消
                    </button>
                    <button
                        type="submit"
                        className="primary"
                        disabled={busy || !stopped || !changed}
                    >
                        {busy ? "正在保存…" : "保存"}
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}
