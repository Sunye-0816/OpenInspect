// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 参数面板里“模型文件”上面的下拉框：从模型库里选任务对得上的模型，选中后写相对流程文件所在目录的路径。
// 有训练报告的模型旁边给建议阈值，点一下填进阈值参数。路径也可以照旧在下面的文本框里自己写。

import type { ParamInfo } from "../api/types";
import { useModels } from "../modelList";
import { fileAt, problemText, relativePath, suggestedThreshold, taskText } from "../models";
import "../models.css";
import { formatNumber } from "../text";

interface Props {
    task: string;
    // 流程文件所在的目录。
    dir: string;
    path: unknown;
    editable: boolean;
    // 建议阈值填到哪个参数、它现在的值；算子没有阈值参数时为 null。
    threshold: { def: ParamInfo; value: unknown } | null;
    onSet(name: string, value: unknown): void;
    onPick(path: string): void;
}

export function ModelPicker(props: Props) {
    const { task, dir, path, editable, threshold, onSet, onPick } = props;
    const { models, error } = useModels();
    const current = fileAt(models ?? [], dir, path);
    const choices = (models ?? []).filter((m) => m.meta?.task === task);
    const problem = current === undefined ? null : problemText(current);
    const suggested = current === undefined ? null : suggestedThreshold(current);
    // 指着的模型任务对不上、用不了时也列出来，免得看着像没选。
    if (current !== undefined && !choices.includes(current)) choices.unshift(current);

    let empty = "从模型库选…";
    if (models === null) empty = error === null ? "正在读模型库…" : "读不到模型库";
    else if (choices.length === 0) empty = `模型库里没有${taskText(task)}模型`;

    return (
        <div className="model-picker" data-testid="model-picker">
            <select
                aria-label="从模型库选"
                value={current?.name ?? ""}
                disabled={!editable || choices.length === 0}
                onChange={(e) => {
                    const model = choices.find((m) => m.name === e.target.value);
                    if (model !== undefined) onPick(relativePath(dir, model.path));
                }}
            >
                {current === undefined && <option value="">{empty}</option>}
                {choices.map((m) => (
                    <option key={m.name} value={m.name}>
                        {m.name}
                        {m.evaluation_only && "（仅测试）"}
                    </option>
                ))}
            </select>
            {current !== undefined && problem !== null && (
                <p className="error">这个模型用不了：{problem}</p>
            )}
            {current?.meta != null && current.meta.task !== task && (
                <p className="error">
                    这是{taskText(current.meta.task)}模型，这里要{taskText(task)}模型。
                </p>
            )}
            {current?.evaluation_only === true && (
                <p className="error">仅测试：不能用在交付的产品上。</p>
            )}
            {suggested !== null && threshold !== null && (
                <p className="model-threshold">
                    建议阈值 {formatNumber(suggested)}
                    <button
                        type="button"
                        disabled={!editable || threshold.value === suggested}
                        onClick={() => onSet(threshold.def.name, suggested)}
                    >
                        {threshold.value === suggested ? "已填" : "填进去"}
                    </button>
                </p>
            )}
        </div>
    );
}
