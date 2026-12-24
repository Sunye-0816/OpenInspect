// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 导入字模：从别的电脑下载的字模文件，起个名字放进这台电脑的字模库。有同名的时写明会换掉它。

import { type FormEvent, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { FontContent, FontInfo } from "../api/types";
import { parseFontFile } from "../fonts";
import { modelNameError } from "../models";
import { ModalDialog } from "./ModalDialog";

// 字模文件一般几百 KB；再大的不读。
const MAX_FONT_BYTES = 16 * 1024 * 1024;

interface Props {
    fonts: readonly FontInfo[];
    onDone(font: FontInfo): void;
    onCancel(): void;
}

export function ImportFontDialog({ fonts, onDone, onCancel }: Props) {
    const [content, setContent] = useState<FontContent | null>(null);
    const [name, setName] = useState("");
    const [saving, setSaving] = useState(false);
    const [error, setError] = useState<string | null>(null);
    // 名字不分大小写（Windows 的文件名）。
    const same = fonts.find((f) => f.name.toLowerCase() === name.toLowerCase());

    async function choose(file: File | undefined) {
        if (file === undefined) return;
        setContent(null);
        setError(null);
        if (file.size > MAX_FONT_BYTES) {
            setError(`${file.name} 太大，不是字模文件`);
            return;
        }
        const font = parseFontFile(file.name, await file.text());
        if (typeof font === "string") {
            setError(font);
            return;
        }
        setContent(font.content);
        setName(font.name);
    }

    async function submit(e: FormEvent) {
        e.preventDefault();
        if (content === null || saving) return;
        const wrong = modelNameError(name);
        if (wrong !== null) {
            setError(`名字${wrong}`);
            return;
        }
        setSaving(true);
        setError(null);
        try {
            const saved = await api.saveFont(same?.name ?? name, content, same?.revision ?? null);
            onDone(saved.font);
        } catch (err) {
            const detail = err instanceof ApiError && err.reason === "bad_font" ? err.message : "";
            const text = err instanceof ApiError ? describeError(err) : String(err);
            setError(detail === "" ? text : `${text}（${detail}）`);
            setSaving(false);
        }
    }

    return (
        <ModalDialog title="导入字模" onCancel={onCancel}>
            <form onSubmit={(e) => void submit(e)}>
                <label>
                    字模文件
                    <input
                        type="file"
                        accept=".json,application/json"
                        disabled={saving}
                        onChange={(e) => void choose(e.target.files?.[0])}
                    />
                </label>
                {content !== null && (
                    <label>
                        名字
                        <input
                            type="text"
                            value={name}
                            disabled={saving}
                            onChange={(e) => setName(e.target.value)}
                        />
                    </label>
                )}
                {content !== null && same !== undefined && (
                    <p className="error" role="status">
                        已经有“{same.name}”了，导入会换掉它。旧的在数据目录的 backups 里留一份。
                    </p>
                )}
                {error !== null && (
                    <p className="error" role="alert" data-testid="import-font-error">
                        {error}
                    </p>
                )}
                <div className="actions">
                    <button type="button" onClick={onCancel}>
                        取消
                    </button>
                    <button type="submit" className="primary" disabled={content === null || saving}>
                        {same === undefined ? "导入" : "换掉"}
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}
