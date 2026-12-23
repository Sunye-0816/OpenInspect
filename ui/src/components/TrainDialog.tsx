// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 开始训练：要选的只有数据集、检测还是分割、尺寸、从哪开始、几轮，其余收在“更多参数”里。检测正在运行时
// 按钮变成“停止运行并开始训练”，确认以后先停再开始。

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
    continuable,
    DEFAULT_OPTIONS,
    MODEL_SIZES,
    nextModelName,
    trainProblem,
} from "../training";
import { updateJob } from "../trainingJob";
import { ConfirmDialog } from "./ConfirmDialog";
import { ModalDialog } from "./ModalDialog";

const DINOV2 = "dinov2-small";
const FROM_DINOV2 = { weights: DINOV2 };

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
    const [dinov2, setDinov2] = useState<WeightsInfo | null>(null);
    const [pickedDataset, setDataset] = useState(from?.dataset ?? "");
    const [task, setTask] = useState<TrainRequest["task"]>(from?.task ?? "detect");
    const [variant, setVariant] = useState(from?.variant ?? "nano");
    const [pickedInit, setInit] = useState<TrainRequest["init"]>(from?.init ?? FROM_DINOV2);
    const [pickedOptions, setOptions] = useState<TrainOptions>(from?.options ?? DEFAULT_OPTIONS);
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
                setDatasets(d.datasets.filter((s) => s.kind === "labeled"));
                setDinov2(w.weights.find((x) => x.id === DINOV2) ?? null);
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
    const boxesOnly = chosen !== undefined && chosen.summary?.has_polygons !== true;
    const starts = continuable(models ?? [], task, variant);
    const init =
        "model" in pickedInit && !starts.some((m) => m.name === pickedInit.model)
            ? FROM_DINOV2
            : pickedInit;
    const options = usable.some((d) => d.name === pickedOptions.val_dataset)
        ? pickedOptions
        : { ...pickedOptions, val_dataset: null };
    const name = typedName ?? (dataset === "" ? "" : nextModelName(dataset, models ?? []));
    const running = runState !== null && runState !== "stopped";
    const missingDinov2 = "weights" in init && dinov2?.state === "missing";

    const option = <K extends keyof TrainOptions>(key: K, value: TrainOptions[K]) =>
        setOptions((o) => ({ ...o, [key]: value }));

    function chooseTask(next: TrainRequest["task"]) {
        setTask(next);
        setVariant(MODEL_SIZES.find((s) => s.task === next)?.variant ?? "");
        setInit(FROM_DINOV2);
    }

    const request: TrainRequest = {
        kind: "train",
        model: name,
        task,
        variant,
        dataset,
        init,
        options,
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
            (task === "segment" && boxesOnly ? "这个数据集只标了框，训练分割要标轮廓" : null);
        setError(wrong);
        if (wrong !== null) return;
        if (running) setConfirming(true);
        else void start(false);
    }

    async function fetchDinov2() {
        setError(null);
        try {
            const { job } = await api.startTrainingJob({
                kind: "fetch_weights",
                weights: DINOV2,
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
                        onChange={(e) => setDataset(e.target.value)}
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
                    <label>
                        <input
                            type="radio"
                            name="task"
                            checked={task === "detect"}
                            onChange={() => chooseTask("detect")}
                        />
                        检测（画框）
                    </label>
                    <label title={boxesOnly ? "这个数据集只标了框" : undefined}>
                        <input
                            type="radio"
                            name="task"
                            checked={task === "segment"}
                            disabled={boxesOnly}
                            onChange={() => chooseTask("segment")}
                        />
                        分割（画轮廓）
                    </label>
                </fieldset>
                <label>
                    尺寸
                    <select
                        value={variant}
                        disabled={starting}
                        onChange={(e) => {
                            setVariant(e.target.value);
                            setInit(FROM_DINOV2);
                        }}
                    >
                        {MODEL_SIZES.filter((s) => s.task === task).map((s) => (
                            <option key={s.variant} value={s.variant}>
                                {`${s.variant}：输入 ${s.input} × ${s.input}，`}
                                {s.ms === null ? "耗时没测过" : `约 ${s.ms} 毫秒一张`}
                            </option>
                        ))}
                    </select>
                </label>
                <p className="param-note">
                    越大一般越准，也越慢。毫秒数是在苹果 M2 的处理器上测的，工控机上要实测。
                </p>
                <label>
                    从哪开始
                    <select
                        value={"model" in init ? init.model : ""}
                        disabled={starting}
                        onChange={(e) =>
                            setInit(e.target.value === "" ? FROM_DINOV2 : { model: e.target.value })
                        }
                    >
                        <option value="">DINOv2（第一次训练选它）</option>
                        {starts.map((m) => (
                            <option key={m.name} value={m.name}>
                                接着“{m.name}”训练
                            </option>
                        ))}
                    </select>
                </label>
                {missingDinov2 && (
                    <p className="error">
                        还没下载 DINOv2
                        {dinov2.size_bytes !== null && `（${sizeText(dinov2.size_bytes)}）`}。
                        <button type="button" onClick={() => void fetchDinov2()}>
                            现在下载
                        </button>
                    </p>
                )}
                <label>
                    轮数
                    <input
                        type="number"
                        min={1}
                        max={10000}
                        value={Number.isNaN(options.epochs) ? "" : options.epochs}
                        disabled={starting}
                        onChange={(e) => option("epochs", e.target.valueAsNumber)}
                    />
                </label>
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
                        options={options}
                        others={usable.filter((d) => d.name !== dataset)}
                        option={option}
                    />
                </details>
                {env.devices.length === 0 && (
                    <p className="param-note">
                        这台电脑上没有找到能用的显卡，会用处理器训练，非常慢，适合先拿几十张图试一遍。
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
                        disabled={starting || missingDinov2 || datasets === null}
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
    options: TrainOptions;
    others: DatasetInfo[]; // 能拿来验证的别的数据集
    option<K extends keyof TrainOptions>(key: K, value: TrainOptions[K]): void;
}

const shown = (v: number) => (Number.isNaN(v) ? "" : v);

function MoreOptions({ env, options, others, option }: MoreProps) {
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
            {options.val_dataset === null && (
                <label>
                    留出多少（%）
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
            <label className="more-flip">
                <input
                    type="checkbox"
                    checked={options.flip}
                    onChange={(e) => option("flip", e.target.checked)}
                />
                左右翻转着练（零件分左右时去掉）
            </label>
        </div>
    );
}
