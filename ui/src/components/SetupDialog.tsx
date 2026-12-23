// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 装训练环境：先查这台电脑的显卡、磁盘和网络，给用户看清楚要占多少地方、能不能用显卡，再开始。选的下载来源、
// 代理、位置变了就要重新查。开始以后在“模型”页最上面看进度。

import { type FormEvent, useEffect, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type {
    DownloadSource,
    TrainingEnvironment,
    TrainingSetupCheck,
    TrainingSetupRequest,
} from "../api/types";
import { setupNotes } from "../training";
import { updateJob } from "../trainingJob";
import { ModalDialog } from "./ModalDialog";

interface Props {
    env: TrainingEnvironment;
    title: string;
    onDone(): void;
    onCancel(): void;
}

const errorText = (e: unknown) => (e instanceof ApiError ? describeError(e) : "操作没成功");

export function SetupDialog({ env, title, onDone, onCancel }: Props) {
    const [source, setSource] = useState<DownloadSource>(
        env.source === "official" ? "official" : "china",
    );
    const [proxy, setProxy] = useState("");
    const [dir, setDir] = useState(env.dir);
    const [busy, setBusy] = useState<"checking" | "starting" | null>(null);
    // 按哪些选项查的，选项变了就不算数
    const [checked, setChecked] = useState<{ key: string; check: TrainingSetupCheck } | null>(null);
    const [error, setError] = useState<string | null>(null);

    const request: TrainingSetupRequest = {
        dir: dir.trim(),
        source,
        proxy: proxy.trim() === "" ? null : proxy.trim(),
    };
    const key = JSON.stringify(request);
    const check = checked?.key === key ? checked.check : null;
    const notes = check === null ? [] : setupNotes(check);
    const enough = check !== null && check.free_bytes >= check.needed_bytes;
    // 装好以后换不了地方，要先删掉。
    const installed = env.state !== "not_installed";

    async function runCheck() {
        setBusy("checking");
        setError(null);
        try {
            const result = await api.checkTrainingSetup(request);
            setChecked({ key, check: result.check });
        } catch (e) {
            setError(errorText(e));
        } finally {
            setBusy(null);
        }
    }
    // 打开时先按默认的查一遍。
    useEffect(() => void runCheck(), []);

    async function submit(e: FormEvent) {
        e.preventDefault();
        if (check === null) return runCheck();
        setBusy("starting");
        setError(null);
        try {
            const { job } = await api.installTraining(request);
            updateJob(job);
            onDone();
        } catch (err) {
            setError(errorText(err));
            setBusy(null);
        }
    }

    return (
        <ModalDialog title={title} onCancel={onCancel}>
            <form onSubmit={(e) => void submit(e)}>
                <p className="param-note">
                    {"下载 Python、PyTorch 和训练用的包，装好以后自己训练一次很小的，看能不能用。" +
                        "中途断了再点一次会接着来。"}
                </p>
                <label>
                    从哪下载
                    <select
                        value={source}
                        disabled={busy !== null}
                        onChange={(e) => setSource(e.target.value as DownloadSource)}
                    >
                        <option value="china">国内镜像</option>
                        <option value="official">官方网站</option>
                    </select>
                </label>
                <label>
                    代理（不用就空着）
                    <input
                        type="text"
                        value={proxy}
                        disabled={busy !== null}
                        spellCheck={false}
                        placeholder="http://主机:端口"
                        onChange={(e) => setProxy(e.target.value)}
                    />
                </label>
                <label>
                    装在哪（数据集和训练记录也放在这里）
                    <input
                        type="text"
                        value={dir}
                        disabled={busy !== null || installed}
                        spellCheck={false}
                        onChange={(e) => setDir(e.target.value)}
                    />
                </label>
                {busy === "checking" && <p role="status">正在检查这台电脑和网络</p>}
                {notes.length > 0 && (
                    <ul className="setup-check" data-testid="setup-check">
                        {notes.map((note) => (
                            <li key={note.text} className={note.ok ? "ok" : "warn"}>
                                {note.text}
                            </li>
                        ))}
                    </ul>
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
                        disabled={busy !== null || (check !== null && !enough)}
                    >
                        {check === null ? "检查" : "开始安装"}
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}
