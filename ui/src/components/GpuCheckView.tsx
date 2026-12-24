// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 显卡检查（接口文档 3.25）：选一个模型、用来比较的图和跑多久，看每一步做到哪了、哪里没通过；做完能把结果存成
// 文件，现场调不通时发给开发的人看。

import { type FormEvent, useState } from "react";
import { updateGpuCheck } from "../accelerationState";
import {
    CHECK_LENGTHS,
    CHECK_STATE_TEXT,
    checkableModels,
    checkFailure,
    compareText,
    MAX_CHECK_IMAGES,
    STEP_STATE_TEXT,
    STEP_TEXT,
} from "../acceleration";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { GpuCheck, GpuCheckRequest, GpuCheckTiming, ModelInfo } from "../api/types";
import { useModels } from "../modelList";
import { taskText } from "../models";
import { saveBlob } from "../saveBlob";
import { formatFixed, timeText } from "../text";
import { durationText } from "../training";

type ImageSource = "generated" | "records" | "samples";

// 最近的图的编号。没有时抛出给人看的说明。
async function recentImages(
    source: ImageSource,
    model: ModelInfo,
): Promise<GpuCheckRequest["images"]> {
    if (source === "generated") return undefined;
    if (source === "samples") {
        const { samples } = await api.samples();
        if (samples.length === 0) throw new Error("还没有样图，先在流程页的试跑里上传。");
        return { samples: samples.slice(0, MAX_CHECK_IMAGES).map((s) => s.id) };
    }
    // 只有一部分记录留着图，多读一些再挑。模型用在哪些工位，就用哪些工位的图。
    const query = new URLSearchParams({ limit: "200" });
    for (const id of model.used_by) query.append("station", id);
    const { records } = await api.records(query);
    const kept = records.filter((r) => r.image !== null).slice(0, MAX_CHECK_IMAGES);
    if (kept.length === 0) {
        const where = model.used_by.length === 0 ? "" : `工位 ${model.used_by.join("、")} 的`;
        throw new Error(`最近的${where}运行记录里没有存原图。`);
    }
    return { records: kept.map((r) => r.id) };
}

function Timing({ name, ms }: { name: string; ms: GpuCheckTiming }) {
    return (
        <tr>
            <th scope="row">{name}</th>
            <td>{formatFixed(ms.mean)}</td>
            <td>{formatFixed(ms.p50)}</td>
            <td>{formatFixed(ms.p95)}</td>
            <td>{formatFixed(ms.max)}</td>
        </tr>
    );
}

function CheckResult({ check }: { check: GpuCheck }) {
    const failure = checkFailure(check);
    const compared = compareText(check);
    const { load, speed, environment: env } = check;
    return (
        <div className="check-result" data-testid="check-result">
            <h4>
                {check.state === "running" ? "正在检查" : "最近一次检查"}：
                {check.request.model ?? "只看显卡能不能用"}
                {check.state !== "running" && (
                    <span className={`check-${check.state}`}>{CHECK_STATE_TEXT[check.state]}</span>
                )}
            </h4>
            <p className="param-note">
                {check.started_by} 在 {timeText(check.started_at)} 开始
                {env !== null && env.gpu !== null && `，${env.gpu}，驱动 ${env.driver ?? "—"}`}
            </p>
            <div className="check-body">
                <ol className="check-steps">
                    {check.steps.map((s) => (
                        <li key={s.id} className={`step-${s.state}`} data-testid={`step-${s.id}`}>
                            {STEP_TEXT[s.id]}
                            <span>{STEP_STATE_TEXT[s.state]}</span>
                        </li>
                    ))}
                </ol>
                <div className="check-details">
                    {failure !== null && (
                        <p className="error" data-testid="check-failure">
                            {failure}。
                        </p>
                    )}
                    {load !== null && (
                        <p>
                            第一次准备模型用了 {formatFixed(load.compile_ms / 1000)} 秒，以后加载要{" "}
                            {formatFixed(load.cached_ms / 1000)} 秒。
                        </p>
                    )}
                    {compared !== null && <p data-testid="check-compare">{compared}。</p>}
                    {speed !== null && (
                        <>
                            <table data-testid="check-speed">
                                <thead>
                                    <tr>
                                        <th>一张图几毫秒</th>
                                        <th>平均</th>
                                        <th>中间值</th>
                                        <th>95% 快于</th>
                                        <th>最慢</th>
                                    </tr>
                                </thead>
                                <tbody>
                                    <Timing name={`显卡（${speed.runs} 次）`} ms={speed.gpu_ms} />
                                    <Timing name="CPU" ms={speed.cpu_ms} />
                                </tbody>
                            </table>
                            <p className="param-note">
                                这些速度只自己用：没有 NVIDIA 书面同意，许可协议不许公开。
                            </p>
                        </>
                    )}
                </div>
            </div>
        </div>
    );
}

interface Props {
    check: GpuCheck | null;
    blocked: string | null; // 现在不能开始的原因
}

export function GpuCheckView({ check, blocked }: Props) {
    const { models } = useModels();
    const [name, setName] = useState("");
    const [source, setSource] = useState<ImageSource>("generated");
    const [length, setLength] = useState("100");
    const [busy, setBusy] = useState(false);
    const [error, setError] = useState<string | null>(null);
    const choices = checkableModels(models ?? []);
    const model = choices.find((m) => m.name === name);
    const running = check?.state === "running";

    async function act(action: () => Promise<void>) {
        setBusy(true);
        setError(null);
        try {
            await action();
        } catch (e) {
            setError(
                e instanceof ApiError
                    ? describeError(e)
                    : e instanceof Error
                      ? e.message
                      : String(e),
            );
        } finally {
            setBusy(false);
        }
    }

    function start(e: FormEvent) {
        e.preventDefault();
        void act(async () => {
            const request: GpuCheckRequest =
                model === undefined
                    ? {}
                    : {
                          model: model.name,
                          images: await recentImages(source, model),
                          ...CHECK_LENGTHS.find((l) => l.id === length)?.request,
                      };
            updateGpuCheck((await api.startGpuCheck(request)).check);
        });
    }

    return (
        <section className="gpu-check" aria-label="显卡检查">
            <h3>显卡检查</h3>
            <p className="param-note">
                看这台电脑的显卡能不能用，选了模型的再看显卡算的结果和 CPU
                是不是一样、快多少。换了显卡、驱动或者运行库要重新检查。检查时不能开始运行。
            </p>
            {running && check !== null ? (
                <div className="check-running">
                    <progress value={check.progress.fraction} aria-label="检查进度" />
                    <span>
                        {check.progress.remaining_sec === null
                            ? "正在检查"
                            : `还要${durationText(check.progress.remaining_sec)}`}
                    </span>
                    <button
                        type="button"
                        disabled={busy}
                        onClick={() => void act(async () => void (await api.cancelGpuCheck()))}
                    >
                        {busy ? "正在取消" : "取消检查"}
                    </button>
                </div>
            ) : (
                <form onSubmit={start}>
                    <label>
                        模型
                        <select
                            value={model === undefined ? "" : name}
                            disabled={busy}
                            onChange={(e) => setName(e.target.value)}
                        >
                            <option value="">不选，只看显卡能不能用</option>
                            {choices.map((m) => (
                                <option key={m.name} value={m.name}>
                                    {m.name}（{taskText(m.meta?.task)}）
                                </option>
                            ))}
                        </select>
                    </label>
                    <label>
                        用什么图比
                        <select
                            value={source}
                            disabled={busy || model === undefined}
                            onChange={(e) => setSource(e.target.value as ImageSource)}
                        >
                            <option value="generated">软件自己生成的图</option>
                            <option value="records">最近的运行记录里存的原图（推荐）</option>
                            <option value="samples">最近上传的样图</option>
                        </select>
                    </label>
                    <label>
                        测多久
                        <select
                            value={length}
                            disabled={busy || model === undefined}
                            onChange={(e) => setLength(e.target.value)}
                        >
                            {CHECK_LENGTHS.map((l) => (
                                <option key={l.id} value={l.id}>
                                    {l.text}
                                </option>
                            ))}
                        </select>
                    </label>
                    <button type="submit" className="primary" disabled={busy || blocked !== null}>
                        开始检查
                    </button>
                </form>
            )}
            {blocked !== null && !running && <p className="param-note">{blocked}</p>}
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                </p>
            )}
            {check !== null && <CheckResult check={check} />}
            {check !== null && !running && (
                <button
                    type="button"
                    className="save-check"
                    onClick={() =>
                        saveBlob(
                            new Blob([JSON.stringify(check, null, 2)], {
                                type: "application/json",
                            }),
                            `显卡检查-${check.id}.json`,
                        )
                    }
                >
                    把结果存成文件
                </button>
            )}
        </section>
    );
}
