// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 开始训练：要选的只有数据集、做什么、尺寸、从哪开始、几轮，其余收在“更多参数”里。只用良品图的缺陷检测
// 没有“从哪开始”，按步数算。检测正在运行时按钮变成“停止运行并开始训练”，确认以后先停再开始。

import { type FormEvent, useEffect, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type {
    DatasetInfo,
    RunStateName,
    TrainingEnvironment,
    TrainOptions,
    TrainRequest,
    WeightsInfo,
} from "../api/types";
import { DATASET_STATE_TEXT } from "../datasets";
import { useModels } from "../modelList";
import { sizeText } from "../models";
import {
    ANOMALY_SIZES,
    continuable,
    DEFAULT_OPTIONS,
    defaultInitWeights,
    DFINE_SIZES,
    initialWeights,
    isDFine,
    isPatchCore,
    MODEL_SIZES,
    nextModelName,
    optionsFor,
    trainProblem,
    valDatasetProblem,
    variantText,
} from "../training";
import { updateJob } from "../trainingJob";
import { ConfirmDialog } from "./ConfirmDialog";
import { ModalDialog } from "./ModalDialog";

const defaultInit = (variant: string) => ({ weights: defaultInitWeights(variant) });

type Task = TrainRequest["task"];
const TASKS: { task: Task; text: string; kind: DatasetInfo["kind"] }[] = [
    { task: "detect", text: "检测（画框）", kind: "labeled" },
    { task: "segment", text: "分割（画轮廓）", kind: "labeled" },
    { task: "anomaly", text: "缺陷检测（只用良品图）", kind: "good_defect" },
];

const speedText = (ms: number | null) => (ms === null ? "耗时没测过" : `约 ${ms} 毫秒一张`);

interface SizeOption {
    variant: string;
    text: string;
}

// 尺寸下拉框里的几项；检测分 RF-DETR 和 D-FINE 两组，默认仍是 RF-DETR nano。
function sizeGroups(task: Task): { label: string | null; items: SizeOption[] }[] {
    if (task === "anomaly") {
        return [
            {
                label: null,
                items: ANOMALY_SIZES.map(({ variant, ms }) => ({
                    variant,
                    text: isPatchCore(variant)
                        ? `${variantText(task, variant)}：不用训练，10 来张良品就行，${speedText(ms)}`
                        : `${variantText(task, variant)}：${speedText(ms)}`,
                })),
            },
        ];
    }
    const rfdetr = MODEL_SIZES.filter((s) => s.task === task).map(({ variant, input, ms }) => ({
        variant,
        text: `${variant}：输入 ${input} × ${input}，${speedText(ms)}`,
    }));
    if (task !== "detect") return [{ label: null, items: rfdetr }];
    return [
        { label: "RF-DETR", items: rfdetr },
        {
            label: "D-FINE（快，适合没有显卡的工控机）",
            items: DFINE_SIZES.map(({ variant, input, ms }) => ({
                variant,
                text: `${variantText(task, variant)}：输入 ${input} × ${input}，${speedText(ms)}`,
            })),
        },
    ];
}

interface Props {
    env: TrainingEnvironment;
    runState: RunStateName | null;
    // 照以前的一个任务改参数再训练；null 是从头填。
    from: TrainRequest | null;
    onStarted(id: number): void;
    onCancel(): void;
}

const errorText = (e: unknown) => (e instanceof ApiError ? describeError(e) : "操作没成功");

export function TrainDialog({ env, runState, from, onStarted, onCancel }: Props) {
    const { models } = useModels();
    const [datasets, setDatasets] = useState<DatasetInfo[] | null>(null);
    const [weights, setWeights] = useState<WeightsInfo[]>([]);
    const initialVariant = from?.variant ?? "nano";
    const [pickedDataset, setDataset] = useState(from?.dataset ?? "");
    const [task, setTask] = useState<Task>(from?.task ?? "detect");
    const [variant, setVariant] = useState(initialVariant);
    const [pickedInit, setInit] = useState(from?.init ?? defaultInit(initialVariant));
    const [pickedOptions, setOptions] = useState<TrainOptions>({
        ...DEFAULT_OPTIONS,
        ...from?.options,
    });
    // 没自己改过名字时跟着数据集走。
    const [typedName, setTypedName] = useState<string | null>(null);
    const [confirming, setConfirming] = useState(false);
    const [starting, setStarting] = useState(false);
    const [error, setError] = useState<string | null>(null);

    useEffect(() => {
        let cancelled = false;
        Promise.all([api.datasets(), api.weights()]).then(
            ([d, w]) => {
                if (cancelled) return;
                setDatasets(d.datasets);
                setWeights(w.weights);
            },
            (e: unknown) => {
                if (!cancelled) setError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, []);

    // 照以前的任务填的，数据集、模型可能已经删了：下拉框里没有的当没选。
    const usable = (datasets ?? []).filter((d) => d.state === "ready");
    const chosen = usable.find((d) => d.name === pickedDataset);
    const dataset = chosen?.name ?? "";
    const anomaly = task === "anomaly";
    const patchcore = anomaly && isPatchCore(variant);
    const dfine = isDFine(variant);
    const boxesOnly = chosen?.kind === "labeled" && chosen.summary?.has_polygons !== true;
    const starts = continuable(models ?? [], task, variant);
    const init =
        "model" in pickedInit && !starts.some((m) => m.name === pickedInit.model)
            ? defaultInit(variant)
            : pickedInit;
    const options = usable.some((d) => d.name === pickedOptions.val_dataset)
        ? pickedOptions
        : { ...pickedOptions, val_dataset: null };
    const valDataset = anomaly
        ? undefined
        : usable.find((d) => d.name === options.val_dataset && d.name !== dataset);
    const name = typedName ?? (dataset === "" ? "" : nextModelName(dataset, models ?? []));
    const running = runState !== null && runState !== "stopped";
    const neededWeights = initialWeights(weights, task, variant);
    const missingWeights = (anomaly || "weights" in init) && neededWeights?.state === "missing";

    const option = <K extends keyof TrainOptions>(key: K, value: TrainOptions[K]) =>
        setOptions((o) => ({ ...o, [key]: value }));

    function chooseTask(next: Task) {
        const nextVariant = sizeGroups(next)[0]?.items[0]?.variant ?? "";
        setTask(next);
        setVariant(nextVariant);
        setInit(defaultInit(nextVariant));
    }

    // 良品图只能训练缺陷检测，标好的图只能训练检测和分割：跟着数据集换。
    function chooseDataset(name: string) {
        setDataset(name);
        const kind = usable.find((d) => d.name === name)?.kind;
        const fits = TASKS.filter((t) => t.kind === kind);
        const first = fits[0];
        if (first !== undefined && !fits.some((t) => t.task === task)) chooseTask(first.task);
    }

    // 这种任务为什么不能选，能选时为 undefined。
    function unfit(t: (typeof TASKS)[number]): string | undefined {
        if (chosen === undefined) return undefined;
        if (chosen.kind !== t.kind) {
            return t.kind === "labeled" ? "这个数据集没有标注" : "这个数据集不是良品图";
        }
        return t.task === "segment" && boxesOnly ? "这个数据集只标了框" : undefined;
    }

    const request: TrainRequest = {
        kind: "train",
        model: name,
        task,
        variant,
        dataset,
        ...(anomaly ? {} : { init }),
        options: optionsFor(task, variant, options),
    };

    async function start(stopFirst: boolean) {
        setConfirming(false);
        setStarting(true);
        try {
            if (stopFirst) await api.stopRun();
            const { job } = await api.startTrainingJob(request);
            updateJob(job);
            onStarted(job.id);
        } catch (e) {
            setError(errorText(e));
            setStarting(false);
        }
    }

    function submit(e: FormEvent) {
        e.preventDefault();
        const wrong =
            trainProblem(request) ??
            (task === "segment" && boxesOnly ? "这个数据集只标了框，训练分割要标轮廓" : null) ??
            (chosen !== undefined && valDataset !== undefined
                ? valDatasetProblem(task, chosen, valDataset)
                : null);
        setError(wrong);
        if (wrong !== null) return;
        if (running) setConfirming(true);
        else void start(false);
    }

    async function fetchWeights() {
        if (neededWeights === null) return;
        setError(null);
        try {
            const { job } = await api.startTrainingJob({
                kind: "fetch_weights",
                weights: neededWeights.id,
                accept_evaluation_only: false,
            });
            updateJob(job);
            onCancel();
        } catch (e) {
            setError(errorText(e));
        }
    }

    return (
        <ModalDialog title="开始训练" onCancel={onCancel}>
            {/* 不对的数由 trainProblem 说：浏览器自带的提示在收起来的“更多参数”里出不来。 */}
            <form onSubmit={submit} noValidate>
                <label>
                    数据集
                    <select
                        value={dataset}
                        disabled={starting}
                        onChange={(e) => chooseDataset(e.target.value)}
                    >
                        <option value="">请选择</option>
                        {(datasets ?? []).map((d) => (
                            <option key={d.name} value={d.name} disabled={d.state !== "ready"}>
                                {d.state === "ready"
                                    ? `${d.name}（${d.summary?.images ?? 0} 张图）`
                                    : `${d.name}（${DATASET_STATE_TEXT[d.state]}）`}
                            </option>
                        ))}
                    </select>
                </label>
                {datasets !== null && usable.length === 0 && (
                    <p className="param-note">
                        还没有能用的数据集。先到“数据集”里添加，检查通过以后再来。
                    </p>
                )}
                <fieldset className="dataset-kind" disabled={starting}>
                    <legend>做什么</legend>
                    {TASKS.map((t) => (
                        <label key={t.task} title={unfit(t)}>
                            <input
                                type="radio"
                                name="task"
                                checked={task === t.task}
                                disabled={unfit(t) !== undefined}
                                onChange={() => chooseTask(t.task)}
                            />
                            {t.text}
                        </label>
                    ))}
                </fieldset>
                {anomaly && chosen?.summary?.defect_images === 0 && (
                    <p className="param-note">
                        这个数据集没有缺陷图：能训练，但是不知道能不能把缺陷挑出来，阈值也只能按良品图定。最好放几张缺陷图。
                    </p>
                )}
                <label>
                    尺寸
                    <select
                        value={variant}
                        disabled={starting}
                        onChange={(e) => {
                            const next = e.target.value;
                            setVariant(next);
                            setInit(defaultInit(next));
                        }}
                    >
                        {sizeGroups(task).map((group) =>
                            group.label === null ? (
                                group.items.map((s) => (
                                    <option key={s.variant} value={s.variant}>
                                        {s.text}
                                    </option>
                                ))
                            ) : (
                                <optgroup key={group.label} label={group.label}>
                                    {group.items.map((s) => (
                                        <option key={s.variant} value={s.variant}>
                                            {s.text}
                                        </option>
                                    ))}
                                </optgroup>
                            ),
                        )}
                    </select>
                </label>
                <p className="param-note">
                    {patchcore ? (
                        <>
                            良品比对只看每一小块像不像良品，不管位置：少一个孔、漏装一个件查不出来，这种要用检测数个数。毫秒数是在苹果{" "}
                            M2 的处理器上、输入 {DEFAULT_OPTIONS.size} × {DEFAULT_OPTIONS.size}{" "}
                            时测的，工控机上要实测。
                        </>
                    ) : (
                        <>
                            越大一般越准，也越慢。毫秒数是在苹果 M2 的处理器上
                            {anomaly &&
                                `、输入 ${DEFAULT_OPTIONS.size} × ${DEFAULT_OPTIONS.size} 时`}
                            测的，工控机上要实测。
                            {anomaly && "嫌慢时可以把输入边长改小，不过小缺陷可能看不清。"}
                        </>
                    )}
                </p>
                {!anomaly && (
                    <label>
                        从哪开始
                        <select
                            value={"model" in init ? init.model : ""}
                            disabled={starting}
                            onChange={(e) =>
                                setInit(
                                    e.target.value === ""
                                        ? defaultInit(variant)
                                        : { model: e.target.value },
                                )
                            }
                        >
                            <option value="">
                                {dfine ? "COCO 权重（第一次训练选它）" : "DINOv2（第一次训练选它）"}
                            </option>
                            {starts.map((m) => (
                                <option key={m.name} value={m.name}>
                                    接着“{m.name}”训练
                                </option>
                            ))}
                        </select>
                    </label>
                )}
                {missingWeights && (
                    <p className="error">
                        还没下载 {dfine ? "D-FINE 的权重" : "DINOv2"}
                        {neededWeights.size_bytes !== null &&
                            `（${sizeText(neededWeights.size_bytes)}）`}
                        。
                        <button type="button" onClick={() => void fetchWeights()}>
                            现在下载
                        </button>
                    </p>
                )}
                {anomaly ? (
                    !patchcore && (
                        <label>
                            步数（一步练一批图）
                            <input
                                type="number"
                                min={1}
                                max={1000000}
                                value={shown(options.max_steps)}
                                disabled={starting}
                                onChange={(e) => option("max_steps", e.target.valueAsNumber)}
                            />
                        </label>
                    )
                ) : (
                    <label>
                        轮数
                        <input
                            type="number"
                            min={1}
                            max={10000}
                            value={shown(options.epochs)}
                            disabled={starting}
                            onChange={(e) => option("epochs", e.target.valueAsNumber)}
                        />
                    </label>
                )}
                <label>
                    模型的名字
                    <input
                        type="text"
                        value={name}
                        disabled={starting}
                        spellCheck={false}
                        autoComplete="off"
                        onChange={(e) => setTypedName(e.target.value)}
                    />
                </label>
                <details>
                    <summary>更多参数</summary>
                    <MoreOptions
                        env={env}
                        anomaly={anomaly}
                        patchcore={patchcore}
                        options={options}
                        others={usable.filter((d) => d.name !== dataset && d.kind === "labeled")}
                        option={option}
                    />
                </details>
                {env.devices.length === 0 && (
                    <p className="param-note">
                        {patchcore
                            ? "这台电脑上没有找到能用的显卡，会用处理器，良品比对不训练，几分钟就好。"
                            : "这台电脑上没有找到能用的显卡，会用处理器训练，非常慢，适合先拿几十张图试一遍。"}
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
                        disabled={starting || missingWeights || datasets === null}
                    >
                        {running ? "停止运行并开始训练" : "开始训练"}
                    </button>
                </div>
            </form>
            {confirming && (
                <ConfirmDialog
                    title="停止运行？"
                    message="训练时不能检测。所有工位会停下来，训练完以后要自己点“开始运行”。"
                    confirmText="停止运行并开始训练"
                    onCancel={() => setConfirming(false)}
                    onConfirm={() => void start(true)}
                />
            )}
        </ModalDialog>
    );
}

interface MoreProps {
    env: TrainingEnvironment;
    anomaly: boolean;
    patchcore: boolean;
    options: TrainOptions;
    others: DatasetInfo[]; // 能拿来验证的别的数据集
    option<K extends keyof TrainOptions>(key: K, value: TrainOptions[K]): void;
}

const shown = (v: number) => (Number.isNaN(v) ? "" : v);

function MoreOptions({ env, anomaly, patchcore, options, others, option }: MoreProps) {
    return (
        <div className="more-options">
            <label>
                批大小（显存不够时减半）
                <input
                    type="number"
                    min={1}
                    max={256}
                    value={shown(options.batch_size)}
                    onChange={(e) => option("batch_size", e.target.valueAsNumber)}
                />
            </label>
            {anomaly ? (
                <label>
                    输入边长（14 的倍数）
                    <input
                        type="number"
                        min={112}
                        max={1008}
                        step={14}
                        value={shown(options.size)}
                        onChange={(e) => option("size", e.target.valueAsNumber)}
                    />
                </label>
            ) : (
                <>
                    <label>
                        学习率
                        <input
                            type="number"
                            step="any"
                            value={shown(options.lr)}
                            onChange={(e) => option("lr", e.target.valueAsNumber)}
                        />
                    </label>
                    <label>
                        验证用的图
                        <select
                            value={options.val_dataset ?? ""}
                            onChange={(e) => option("val_dataset", e.target.value || null)}
                        >
                            <option value="">从数据集里留出一部分</option>
                            {others.map((d) => (
                                <option key={d.name} value={d.name}>
                                    用数据集“{d.name}”
                                </option>
                            ))}
                        </select>
                    </label>
                </>
            )}
            {!patchcore && (anomaly || options.val_dataset === null) && (
                <label>
                    {anomaly ? "留出多少良品图做验证（%）" : "留出多少（%）"}
                    <input
                        type="number"
                        min={1}
                        max={99}
                        value={shown(Math.round(options.val_ratio * 100))}
                        onChange={(e) => option("val_ratio", e.target.valueAsNumber / 100)}
                    />
                </label>
            )}
            <label>
                在哪训练
                <select value={options.device} onChange={(e) => option("device", e.target.value)}>
                    <option value="auto">自动选</option>
                    {env.devices.map((d) => (
                        <option key={d.id} value={d.id}>
                            {d.name}
                        </option>
                    ))}
                    <option value="cpu">处理器</option>
                </select>
            </label>
            <label>
                随机种子
                <input
                    type="number"
                    min={0}
                    value={shown(options.seed)}
                    onChange={(e) => option("seed", e.target.valueAsNumber)}
                />
            </label>
            {!anomaly && (
                <label className="more-flip">
                    <input
                        type="checkbox"
                        checked={options.flip}
                        onChange={(e) => option("flip", e.target.checked)}
                    />
                    左右翻转着练（零件分左右时去掉）
                </label>
            )}
        </div>
    );
}
