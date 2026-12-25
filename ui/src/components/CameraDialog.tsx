// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 给一个工位配相机（任务 038、040、043）：上面一排是工位现有的相机，可以加、删、改名、换主相机；下面列出找到的相机，
// 给选中的那一台换。直连查得到、厂商驱动也查得到的相机列两行，选哪行就用哪种方式取图。一次改一台，存进工位文件。
// 带着打开时读到的版本，别人改过就存不上。要先停止运行。

import { type FormEvent, type ReactNode, useCallback, useEffect, useId, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { RunError, RunStateName } from "../api/types";
import {
    type CameraRef,
    cameraFeatures,
    cameraIndex,
    cameraRefOf,
    changeCameras,
    countCameras,
    type FoundCamera,
    GENTL,
    inputProblem,
    isCamera,
    isSameCamera,
    isSimulated,
    MAX_CAMERAS,
    needsTimer,
    otherStationUsing,
    typedCamera,
    withCamera,
} from "../cameraChoice";
import { captureOf } from "../captureMode";
import type { CameraRename } from "../flow/matchCameras";
import { camerasOf, inputOf } from "../stationCamera";
import "../models.css";
import { saveError, saveStationFile } from "../stationFileSave";
import { ModalDialog } from "./ModalDialog";

interface Props {
    station: string;
    content: unknown; // 工位文件的内容
    revision: string;
    runState: RunStateName | null; // 还不知道时为 null
    // rename：这次改了哪台相机的名字，删掉的后一项为 null。
    onSaved(rename?: CameraRename): void;
    onCancel(): void;
}

// saved：不换，还是工位文件里写的那台。
type Pick = { from: "saved" } | { from: "list"; ref: CameraRef } | { from: "manual" };

type Search =
    { state: "searching" } | { state: "done"; cameras: FoundCamera[]; problems: string[] };

const TRANSPORT_TEXT: Record<string, string> = {
    gige: "网口",
    usb3: "USB3",
    cxp: "CoaXPress",
    cl: "Camera Link",
    clhs: "Camera Link HS",
    other: "其他接口",
    sim: "模拟",
};

function whyNot(problem: RunError, driver: string, running: boolean): string {
    if (problem.code === "Unavailable") {
        return running
            ? "OpenInspect 正在用它取图。先停止运行，再点“重新查找”。"
            : "被别的程序占着。关掉那个程序（例如厂商的相机软件），再点“重新查找”。";
    }
    if (problem.code === "FailedPrecondition") {
        return driver === GENTL
            ? "厂商驱动连不上它。网口相机看看 IP 是不是和工控机在同一个网段，再点“重新查找”。"
            : "驱动或者权限不对，打不开。Windows 上按安装指南第 10 节换成 WinUSB 驱动，或者按第 11 节装厂商的驱动，再点“重新查找”。";
    }
    return `现在打不开：${problem.message}`;
}

async function findCameras(): Promise<Search> {
    try {
        const { drivers } = await api.cameras();
        const problems = drivers
            // 没装厂商的驱动是正常的，不算出错。
            .filter((d) => d.error !== null || (!d.available && d.name !== GENTL))
            .map((d) =>
                d.name === GENTL
                    ? `有的厂商驱动出错，它的相机可能没列出来：${d.error?.message}`
                    : `相机驱动 ${d.name} 查找出错：${d.error?.message ?? "驱动不可用"}`,
            );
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
    const [index, setIndex] = useState(0); // 正在改第几台，等于 list.length 时是新加一台
    const [name, setName] = useState<string>(); // 没改过名字时为 undefined
    const [primary, setPrimary] = useState(false);
    const [remove, setRemove] = useState(false);
    const [confirmed, setConfirmed] = useState(false); // 同意移除新加的相机原来的工位
    const [leaveTo, setLeaveTo] = useState<number | null>(null); // 这一台还没保存就点了哪一台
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
    const edited = pick.from !== "saved" || input !== original || primary || remove;
    // 点另一台：这一台改了还没保存时先问一句。
    function select(i: number) {
        if (i === index) setLeaveTo(null);
        else if (edited) setLeaveTo(i);
        else open(i);
    }
    function open(i: number) {
        setLeaveTo(null);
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
    if (pick.from === "manual") ref = typedCamera(manual.trim(), saved, cameras);
    const replacement =
        ref !== null &&
        ref.id !== "" &&
        (saved === null || ref.driver !== saved.driver || ref.id !== saved.id);
    const sameCamera = ref !== null && saved !== null && isSameCamera(ref, saved, cameras);
    const swapWith = ref === null ? null : otherStationUsing(content, station, ref, cameras);
    // 名字空着不算写错，只是还不能保存。
    const nameProblem = input === "" ? "" : inputProblem(list, index, input);
    const twin = ref === null ? -1 : cameraIndex(content, station, ref, cameras);
    const duplicate = twin >= 0 && twin !== index;
    const changed =
        remove ||
        (input !== "" &&
            nameProblem === "" &&
            !duplicate &&
            ref !== null &&
            ref.id !== "" &&
            (replacement || primary || input !== original) &&
            (!adding || !swapWith || confirmed));
    // 换成另一台时，写给原来那台的参数不一定合适。模拟相机的一定不合适。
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
            if (remove) onSaved([original, null]);
            else onSaved(!adding && input !== original ? [original, input] : undefined);
        } catch (err) {
            setError(saveError(err));
            setBusy(false);
        }
    }

    const row = (camera: FoundCamera) => {
        const isSaved = saved !== null && isCamera(saved, camera);
        const own: CameraRef = { driver: camera.driver, id: camera.id };
        const at = cameraIndex(content, station, own, cameras);
        const otherWay = !isSaved && at === index; // 就是在用的那台，换一种方式取图
        const mate = at === index ? undefined : list[at];
        const user = at >= 0 ? null : otherStationUsing(content, station, own, cameras);
        const picked = pick.from === "list" && isCamera(pick.ref, camera);
        const facts = [
            camera.address !== "" && `IP ${camera.address}`,
            camera.serial !== "" && `序列号 ${camera.serial}`,
            isSaved && "这个工位在用",
            otherWay &&
                `就是这个工位在用的那台，选这行改成${camera.driver === GENTL ? "用厂商驱动" : "直连"}`,
            mate !== undefined && `这个工位的 ${inputOf(mate)} 在用`,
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
                            {camera.driver === GENTL ? "，厂商驱动" : ""}
                        </span>
                    </>
                }
                checked={picked || (isSaved && pick.from === "saved")}
                disabled={busy || (camera.problem !== null && !isSaved) || mate !== undefined}
                onPick={() => choose(isSaved ? { from: "saved" } : { from: "list", ref: own })}
            >
                <p>{facts.join("，")}</p>
                {camera.problem !== null && (
                    <p className="error" title={camera.problem.message}>
                        {whyNot(
                            camera.problem,
                            camera.driver,
                            !stopped && (at >= 0 || user !== null),
                        )}
                    </p>
                )}
            </Choice>
        );
    };

    const others = swapWith === null ? 0 : camerasOf(content, swapWith).length;
    const timerWhy =
        captureOf(content, station) === null
            ? "现在没选过拍照方式，或者写的认不出来"
            : "几台相机各自连续出图凑不成一件";

    return (
        <ModalDialog
            title={`工位 ${station} 用哪些相机`}
            className="camera-dialog"
            onCancel={onCancel}
        >
            <form onSubmit={(e) => void submit(e)}>
                <fieldset className="camera-list" disabled={busy}>
                    <legend>工位相机</legend>
                    {list.map((camera, i) => (
                        <button
                            type="button"
                            title={`${inputOf(camera)}：${String(camera.id)}`}
                            key={i}
                            aria-pressed={index === i}
                            onClick={() => select(i)}
                        >
                            {i === 0 && list.length > 1 ? "主 · " : ""}
                            {inputOf(camera)}
                        </button>
                    ))}
                    <button
                        type="button"
                        title={`一个工位最多 ${MAX_CAMERAS} 台`}
                        disabled={list.length >= MAX_CAMERAS}
                        aria-pressed={adding}
                        onClick={() => select(list.length)}
                    >
                        添加相机
                    </button>
                    {list.length > 1 && saved !== null && (
                        <p className="capture-about" data-testid="camera-id">
                            {original} 是 {saved.id}
                        </p>
                    )}
                </fieldset>
                {leaveTo !== null && edited && (
                    <p className="camera-leave" role="alert">
                        {adding ? "新加的这台还没保存。" : `${original} 还没保存。`}
                        <button type="button" disabled={busy} onClick={() => open(leaveTo)}>
                            放弃改动
                        </button>
                    </p>
                )}
                <div className="camera-actions">
                    <label>
                        相机名
                        <input
                            type="text"
                            autoComplete="off"
                            spellCheck={false}
                            disabled={busy || remove}
                            value={input}
                            placeholder="例如 side"
                            aria-invalid={!remove && nameProblem !== ""}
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
                {!remove && nameProblem !== "" && <p className="error">{nameProblem}</p>}
                {!remove && input === "" && (
                    <p className="capture-about">
                        起个名字，流程里用它认这台相机的图。只能用字母、数字和下划线，不能以数字开头。
                    </p>
                )}
                {adding && needsTimer(content, station) && (
                    <p className="capture-about">
                        {timerWhy}，保存后改为定时拍照，每 1000 毫秒拍一件。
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
                                    : `找到 ${countCameras(cameras)} 台相机`}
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
                            <div className="camera-choices" role="radiogroup" aria-label="相机">
                                {saved !== null && !savedListed && (
                                    <Choice
                                        label={saved.id}
                                        checked={pick.from === "saved"}
                                        disabled={busy}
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
                                    disabled={busy}
                                    onPick={() => choose({ from: "manual" })}
                                >
                                    <p>相机还没接上，或者在别的网段查不到时，写它的 IP 或编号。</p>
                                    {pick.from === "manual" && (
                                        <input
                                            type="text"
                                            aria-label="相机的 IP 或编号"
                                            disabled={busy}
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
                                    {pick.from === "manual" && duplicate && (
                                        <p className="error">
                                            这个工位的 {inputOf(list[twin]!)} 已经在用这台相机。
                                        </p>
                                    )}
                                </Choice>
                            </div>
                        )}
                        {search.state === "done" && cameras.length === 0 && (
                            <p className="capture-about" data-testid="camera-none">
                                查不到时，看看相机的电源和线。网口相机要和工控机在同一个网段；USB3
                                相机要插在 USB 3.0
                                的口上。接采集卡的相机要先装厂商的软件，装完重启电脑。
                            </p>
                        )}
                        {adding && swapWith && (
                            <label className="camera-drop">
                                <input
                                    type="checkbox"
                                    checked={confirmed}
                                    disabled={busy}
                                    onChange={(e) => setConfirmed(e.target.checked)}
                                />
                                确认从工位文件中移除整个工位 {swapWith}
                                {others > 1 ? `（它有 ${others} 台相机）` : ""}
                                ，它的流程文件留在原处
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
