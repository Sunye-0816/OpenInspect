// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 新建 Python 算子：起名字，选一个模板；传了 .py 文件的只起名字。只是打开编辑，存的时候才写到服务那边。

import { type FormEvent, useState } from "react";
import type { PythonOperator } from "../api/types";
import { PYTHON_PREFIX, scriptNameError, scriptNameOf } from "../python";
import { SCRIPT_TEMPLATES } from "../scriptTemplates";
import { ModalDialog } from "./ModalDialog";

export interface ScriptFile {
    fileName: string;
    source: string;
}

interface Props {
    scripts: readonly PythonOperator[];
    file: ScriptFile | null; // 传上来的，null 是从模板新建
    // replaced：已经有同名的，存的时候换掉它。
    onDone(name: string, source: string, replaced: PythonOperator | null): void;
    onCancel(): void;
}

export function NewScriptDialog({ scripts, file, onDone, onCancel }: Props) {
    const [name, setName] = useState(file === null ? "" : scriptNameOf(file.fileName));
    const [template, setTemplate] = useState(SCRIPT_TEMPLATES[0]);
    const [error, setError] = useState<string | null>(null);
    const same = scripts.find((s) => s.name === name) ?? null;

    function submit(e: FormEvent) {
        e.preventDefault();
        const wrong = scriptNameError(name);
        if (wrong !== null) {
            setError(`名字不能用：${wrong}`);
        } else if (file === null && same !== null) {
            setError(`已经有 ${name} 了，换个名字`);
        } else {
            onDone(name, file?.source ?? template.source, same);
        }
    }

    return (
        <ModalDialog
            title={file === null ? "新建 Python 算子" : `上传 ${file.fileName}`}
            onCancel={onCancel}
        >
            <form onSubmit={submit}>
                <label>
                    名字
                    <input
                        type="text"
                        value={name}
                        placeholder="例如 dark_spots"
                        spellCheck={false}
                        autoComplete="off"
                        autoFocus
                        onChange={(e) => {
                            setName(e.target.value);
                            setError(null);
                        }}
                    />
                </label>
                <p className="param-note">
                    小写字母、数字和下划线，以后不能改。流程里叫 {PYTHON_PREFIX}
                    {name || "名字"}，中文名写在脚本的 label 里。
                </p>
                {file === null && (
                    <fieldset className="script-templates">
                        <legend>从哪个模板开始写</legend>
                        {SCRIPT_TEMPLATES.map((t) => (
                            <label key={t.id}>
                                <input
                                    type="radio"
                                    name="template"
                                    checked={template.id === t.id}
                                    onChange={() => setTemplate(t)}
                                />
                                {t.text}
                            </label>
                        ))}
                    </fieldset>
                )}
                {file !== null && same !== null && (
                    <p className="error" role="status">
                        已经有 {name} 了，存的时候会换掉它。旧的在数据目录的 backups 里留一份。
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
                    <button type="submit" className="primary">
                        打开编辑
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}
