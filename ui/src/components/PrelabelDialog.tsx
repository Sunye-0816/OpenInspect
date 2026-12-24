// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一批图先自动标：给每个类别写一个英文的叫法，SAM 3 把没标的图都标一遍，结果在标注页里等人确认。
// 上次写的叫法从最近的任务里拿。检测正在运行时先停再开始，和训练一样。

import { type FormEvent, useEffect, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { DatasetImages, PrelabelRequest, RunStateName } from "../api/types";
import { lastPrelabel, prelabelProblem, startPhrases } from "../prelabel";
import { updateJob } from "../trainingJob";
import { ConfirmDialog } from "./ConfirmDialog";
import { ModalDialog } from "./ModalDialog";

const RECENT_JOBS = 50;

const errorText = (e: unknown) => (e instanceof ApiError ? describeError(e) : "操作没成功");

interface Props {
    dataset: string;
    runState: RunStateName | null;
    onClose(): void;
}

export function PrelabelDialog({ dataset, runState, onClose }: Props) {
    const [listing, setListing] = useState<DatasetImages | null>(null);
    const [ready, setReady] = useState(true); // SAM 3 的权重导入了
    const [phrases, setPhrases] = useState<ReadonlyMap<number, string>>(new Map());
    const [threshold, setThreshold] = useState(0.5);
    const [confirming, setConfirming] = useState(false);
    const [starting, setStarting] = useState(false);
    const [error, setError] = useState<string | null>(null);

    useEffect(() => {
        let cancelled = false;
        const all = [
            api.datasetImages(dataset),
            api.weights(),
            api.trainingJobs(RECENT_JOBS),
        ] as const;
        Promise.all(all).then(
            ([images, { weights }, { jobs }]) => {
                if (cancelled) return;
                const last = lastPrelabel(jobs, dataset);
                setListing(images);
                setReady(weights.some((w) => w.id === "sam3" && w.state === "ready"));
                setPhrases(startPhrases(images.classes, last));
                if (last !== null) setThreshold(last.threshold);
            },
            (e: unknown) => {
                if (!cancelled) setError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [dataset]);

    const classes = listing?.classes ?? [];
    const images = (listing?.images ?? []).filter((i) =>
        ["unlabeled", "suggested"].includes(i.state),
    );
    const suggested = images.filter((i) => i.state === "suggested").length;
    const running = runState !== null && runState !== "stopped";
    const request: PrelabelRequest = {
        kind: "prelabel",
        dataset,
        prompts: classes.flatMap((c) => {
            const text = (phrases.get(c.id) ?? "").trim();
            return text === "" ? [] : [{ class_id: c.id, text }];
        }),
        threshold,
    };

    async function start(stopFirst: boolean) {
        setConfirming(false);
        setStarting(true);
        try {
            if (stopFirst) await api.stopRun();
            const { job } = await api.startTrainingJob(request);
            updateJob(job);
            onClose();
        } catch (e) {
            setError(errorText(e));
            setStarting(false);
        }
    }

    function submit(e: FormEvent) {
        e.preventDefault();
        const wrong = prelabelProblem(request);
        setError(wrong);
        if (wrong !== null) return;
        if (running) setConfirming(true);
        else void start(false);
    }

    const usable = ready && classes.length > 0 && images.length > 0;
    return (
        <ModalDialog title={`自动标“${dataset}”`} onCancel={onClose}>
            <form onSubmit={submit} noValidate>
                {listing === null && error === null && <p className="placeholder">正在读数据集…</p>}
                {listing !== null && !ready && (
                    <p>
                        自动标要用 SAM 3，还没有它的权重。它要自己向 Meta
                        申请，批准以后到“权重和转换”里从文件导入。没有它可以在标注页里用“点选”，点一下出一个轮廓。
                    </p>
                )}
                {listing !== null && ready && classes.length === 0 && (
                    <p>还没有类别。先到“标注”里加上类别，再来自动标。</p>
                )}
                {listing !== null && ready && classes.length > 0 && images.length === 0 && (
                    <p>所有的图都标好了，没有要自动标的。</p>
                )}
                {usable && (
                    <>
                        <p>
                            把 {images.length} 张没标的图都标一遍
                            {suggested > 0 &&
                                `（其中 ${suggested} 张自动标过、还没确认，会重新标）`}
                            。标出来的都要你在“标注”里确认过才算数。
                        </p>
                        <fieldset className="prelabel-classes" disabled={starting}>
                            <legend>每个类别用英文怎么叫（不写的类别不标）</legend>
                            {classes.map((c, i) => (
                                <label key={c.id}>
                                    <span title={c.name}>{c.name}</span>
                                    <input
                                        type="text"
                                        value={phrases.get(c.id) ?? ""}
                                        maxLength={100}
                                        spellCheck={false}
                                        autoComplete="off"
                                        placeholder={i === 0 ? "例如 screw hole" : undefined}
                                        onChange={(e) => {
                                            setPhrases(new Map(phrases).set(c.id, e.target.value));
                                            setError(null);
                                        }}
                                    />
                                </label>
                            ))}
                        </fieldset>
                        <label>
                            至少多大把握才标：{Math.round(threshold * 100)}%
                            <input
                                type="range"
                                min={0.1}
                                max={0.9}
                                step={0.05}
                                value={threshold}
                                disabled={starting}
                                onChange={(e) => setThreshold(e.target.valueAsNumber)}
                            />
                        </label>
                        <p className="param-note">
                            只认英文，写常见的叫法。孔、螺钉这类常见的东西找得准一些，工业缺陷不一定认得：先拿几张图建个小数据集试试。没有
                            NVIDIA 显卡时很慢，一张图要几十秒。
                        </p>
                    </>
                )}
                {error !== null && (
                    <p className="error" role="alert">
                        {error}
                    </p>
                )}
                <div className="actions">
                    <button type="button" onClick={onClose}>
                        {usable ? "取消" : "关闭"}
                    </button>
                    {usable && (
                        <button type="submit" className="primary" disabled={starting}>
                            {running ? "停止运行并开始自动标" : "开始自动标"}
                        </button>
                    )}
                </div>
            </form>
            {confirming && (
                <ConfirmDialog
                    title="停止运行？"
                    message="自动标的时候不能检测。所有工位会停下来，做完以后要自己点“开始运行”。"
                    confirmText="停止运行并开始自动标"
                    onCancel={() => setConfirming(false)}
                    onConfirm={() => void start(true)}
                />
            )}
        </ModalDialog>
    );
}
