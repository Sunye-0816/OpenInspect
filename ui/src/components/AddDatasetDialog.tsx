// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 添加数据集：选装着图片和标注的文件夹，起个名字，一个个文件传上去，传完自动检查。也用来往已有的数据集
// 里补文件：路径一样的换成新的。

import { type FormEvent, useEffect, useMemo, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { DatasetInfo, DatasetKind } from "../api/types";
import { DATASET_KIND_TEXT, type FolderFile, pickFolder } from "../datasets";
import { uploadFiles } from "../datasetUpload";
import { modelNameError, sizeText } from "../models";
import { updateJob } from "../trainingJob";
import { ModalDialog } from "./ModalDialog";

interface Picked extends FolderFile {
    file: File;
}

interface Props {
    // 往这个数据集里补文件；null 是新建一个。
    dataset: DatasetInfo | null;
    // 传完了，name 是哪个数据集。
    onDone(name: string): void;
    onCancel(): void;
}

export function AddDatasetDialog({ dataset, onDone, onCancel }: Props) {
    const [kind, setKind] = useState<DatasetKind>(dataset?.kind ?? "labeled");
    const [chosen, setChosen] = useState<Picked[]>([]);
    const [name, setName] = useState(dataset?.name ?? "");
    // 传了几个文件；没在传时为 null。
    const [sent, setSent] = useState<number | null>(null);
    const [error, setError] = useState<string | null>(null);
    const [created, setCreated] = useState(false); // 这次新建好了，还没传完
    const done = useRef(new Set<string>());
    const abort = useRef<AbortController | null>(null);
    const uploading = useRef<Promise<void>>(Promise.resolve());
    useEffect(() => () => abort.current?.abort(), []);

    // 可能有上万个文件，传的时候每传完一个都要重画，不能每次重算。
    const folder = useMemo(
        () => (chosen.length === 0 ? null : pickFolder(chosen, kind, dataset?.labeled_here)),
        [chosen, kind, dataset],
    );
    const busy = sent !== null;

    function choose(list: FileList | null) {
        const files = [...(list ?? [])].map((file) => ({
            path: file.webkitRelativePath,
            size: file.size,
            file,
        }));
        setChosen(files);
        done.current.clear();
        setError(null);
        if (dataset === null && !created) setName(files[0]?.path.split("/")[0] ?? "");
    }

    async function upload(signal: AbortSignal): Promise<void> {
        if (folder === null) return;
        if (dataset === null && !created) {
            await api.createDataset(name, kind);
            setCreated(true);
        }
        const items = folder.files.map(({ path, file }) => ({ path, file: file.file }));
        await uploadFiles(name, items, done.current, () => setSent(done.current.size), signal);
    }

    async function submit(e: FormEvent) {
        e.preventDefault();
        if (folder === null || folder.problem !== null || busy) return;
        const wrong = modelNameError(name);
        if (wrong !== null) {
            setError(`名字${wrong}`);
            return;
        }
        const control = new AbortController();
        abort.current = control;
        setError(null);
        setSent(done.current.size);
        uploading.current = upload(control.signal);
        try {
            await uploading.current;
        } catch (err) {
            if (control.signal.aborted) return;
            setError(err instanceof ApiError ? describeError(err) : "读不了选的文件，请重新选");
            setSent(null);
            return;
        }
        // 只有图片：接着去标，标完再检查。
        if (kind === "labeled" && folder.labels === 0 && dataset?.labeled_here !== true) {
            onDone(name);
            return;
        }
        // 有别的任务在跑时检查不了，先放着，做完以后在数据集里点“检查”。
        await api.startTrainingJob({ kind: "check_dataset", dataset: name }).then(
            ({ job }) => updateJob(job),
            () => undefined,
        );
        onDone(name);
    }

    // 新建的没传完就不要了：等正在传的停下来，把传了一半的删掉。
    async function cancel() {
        abort.current?.abort();
        await uploading.current.catch(() => undefined);
        if (created) await api.deleteDataset(name).catch(() => undefined);
        onCancel();
    }

    const title = dataset === null ? "添加数据集" : `补充“${dataset.name}”的文件`;
    return (
        <ModalDialog title={title} onCancel={() => void cancel()}>
            <form onSubmit={(e) => void submit(e)}>
                {dataset === null && (
                    <fieldset className="dataset-kind" disabled={busy || created}>
                        <legend>用来训练什么</legend>
                        {(["labeled", "good_defect"] as const).map((k) => (
                            <label key={k}>
                                <input
                                    type="radio"
                                    name="kind"
                                    checked={kind === k}
                                    onChange={() => setKind(k)}
                                />
                                {DATASET_KIND_TEXT[k]}
                            </label>
                        ))}
                    </fieldset>
                )}
                <label>
                    文件夹
                    <input
                        type="file"
                        webkitdirectory=""
                        disabled={busy}
                        onChange={(e) => choose(e.target.files)}
                    />
                </label>
                <p className="param-note">
                    {kind === "labeled"
                        ? "只有图片也行，传完在“标注”里标。已经用别的软件标好的，连标注一起选：COCO（.json）和 YOLO（.txt）自动识别；要训练分割得用 COCO，标多边形。"
                        : "文件夹里建两个子文件夹：good 放良品图，defect 放缺陷图（可以没有），不用标注。"}
                    {dataset !== null && "路径一样的文件换成新的，别的不动。"}
                </p>
                {folder !== null && folder.problem === null && (
                    <p data-testid="picked-folder">
                        {folder.images} 张图
                        {folder.labels > 0 && `，${folder.labels} 个标注文件`}
                        {kind === "labeled" && folder.labels === 0 && "，没有标注文件"}，共{" "}
                        {sizeText(folder.bytes)}
                        {folder.skipped > 0 && `；另有 ${folder.skipped} 个文件用不着，不传`}
                    </p>
                )}
                {folder?.problem != null && (
                    <p className="error" role="alert">
                        {folder.problem}
                    </p>
                )}
                {dataset === null && (
                    <label>
                        名字
                        <input
                            type="text"
                            value={name}
                            disabled={busy || created}
                            spellCheck={false}
                            autoComplete="off"
                            onChange={(e) => {
                                setName(e.target.value);
                                setError(null);
                            }}
                        />
                    </label>
                )}
                {busy && folder !== null && (
                    <div className="import-progress">
                        <progress value={sent / folder.files.length} aria-label="上传进度" />
                        正在上传 {sent} / {folder.files.length} 个文件，传完以前别关这个页面
                    </div>
                )}
                {error !== null && (
                    <p className="error" role="alert" data-testid="dataset-error">
                        {error}
                    </p>
                )}
                <div className="actions">
                    <button type="button" onClick={() => void cancel()}>
                        取消
                    </button>
                    <button
                        type="submit"
                        className="primary"
                        disabled={busy || folder === null || folder.problem !== null}
                    >
                        {done.current.size > 0 ? "接着传" : "上传"}
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}
