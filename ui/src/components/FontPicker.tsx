// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 参数面板里“字模文件”上面的下拉框：从字模库里选，选中后写相对流程文件所在目录的路径；下面写教过哪些字。
// 路径也可以照旧在下面的文本框里自己写。

import { useFonts } from "../fontList";
import { fontProblemText, taughtText } from "../fonts";
import { fileAt, relativePath } from "../models";
import "../models.css";

interface Props {
    // 流程文件所在的目录。
    dir: string;
    path: unknown;
    editable: boolean;
    onPick(path: string): void;
}

export function FontPicker({ dir, path, editable, onPick }: Props) {
    const { items: fonts, error } = useFonts();
    const current = fileAt(fonts ?? [], dir, path);
    const problem = current === undefined ? null : fontProblemText(current);

    let empty = "从字模库选…";
    if (fonts === null) empty = error === null ? "正在读字模库…" : "读不到字模库";
    else if (fonts.length === 0) empty = "字模库里还没有字模";

    return (
        <div className="model-picker" data-testid="font-picker">
            <select
                aria-label="从字模库选"
                value={current?.name ?? ""}
                disabled={!editable || fonts === null || fonts.length === 0}
                onChange={(e) => {
                    const font = fonts?.find((f) => f.name === e.target.value);
                    if (font !== undefined) onPick(relativePath(dir, font.path));
                }}
            >
                {current === undefined && <option value="">{empty}</option>}
                {fonts?.map((f) => (
                    <option key={f.name} value={f.name}>
                        {f.name}
                    </option>
                ))}
            </select>
            {problem !== null && <p className="error">{problem}</p>}
            {current !== undefined && problem === null && (
                <p className="font-taught">{taughtText(current)}</p>
            )}
        </div>
    );
}
