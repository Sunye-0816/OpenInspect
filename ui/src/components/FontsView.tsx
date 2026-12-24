// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 字模库：左边是列表，右边是选中的字模文件里教过的每个样子。工程师能改错字、去掉教坏的样子，能导入、下载、删除，
// 操作工只能看。教新的字在流程里做（读文字节点的“教字模…”）。

import { useEffect, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { FontContent, FontInfo } from "../api/types";
import { useFonts } from "../fontList";
import { fontProblemText, glyphGroups } from "../fonts";
import { sizeText } from "../models";
import "../models.css";
import "../fonts.css";
import { saveBlob } from "../saveBlob";
import { timeText } from "../text";
import { CharInput } from "./CharInput";
import { ConfirmDialog } from "./ConfirmDialog";
import { GlyphImage } from "./GlyphImage";
import { ImportFontDialog } from "./ImportFontDialog";

function errorText(e: unknown): string {
    if (!(e instanceof ApiError)) return "操作没成功";
    const usedBy = (e.body as { used_by?: string[] } | null)?.used_by ?? [];
    const who = usedBy.length === 0 ? "" : `工位 ${usedBy.join("、")} 的流程`;
    return who + describeError(e);
}

// 没存的改动，按样子在文件里排第几记：改成了什么字，null 是去掉。
type Changes = ReadonlyMap<number, string | null>;

const NO_CHANGES: Changes = new Map();

interface PanelProps {
    font: FontInfo;
    canEdit: boolean;
    onDeleted(): void;
}

function FontPanel({ font, canEdit, onDeleted }: PanelProps) {
    // 读到的内容和它的版本：别人改了时，手上有没存的改动就先不换。
    const [read, setRead] = useState<{ content: FontContent | null; revision: string } | null>(
        null,
    );
    const [changes, setChanges] = useState(NO_CHANGES);
    const [busy, setBusy] = useState(false);
    const [error, setError] = useState<string | null>(null);
    const [confirming, setConfirming] = useState(false);
    const dirty = changes.size > 0;
    const stale = read !== null && read.revision !== font.revision;

    useEffect(() => {
        if (dirty) return;
        let cancelled = false;
        api.font(font.name).then(
            (r) => {
                if (cancelled) return;
                setRead({ content: r.content, revision: r.font.revision });
                setError(null);
            },
            (e: unknown) => {
                if (!cancelled) setError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [font.name, font.revision, dirty]);

    async function run(action: () => Promise<void>) {
        setBusy(true);
        setError(null);
        try {
            await action();
        } catch (e) {
            setError(errorText(e));
        } finally {
            setBusy(false);
        }
    }

    async function save() {
        if (read === null || read.content === null) return;
        const glyphs = read.content.glyphs.flatMap((glyph, i) => {
            const char = changes.has(i) ? changes.get(i) : glyph.char;
            return char == null ? [] : [{ ...glyph, char }];
        });
        const next = { ...read.content, glyphs };
        const saved = await api.saveFont(font.name, next, read.revision);
        setRead({ content: next, revision: saved.font.revision });
        setChanges(NO_CHANGES);
    }

    function change(index: number, char: string | null) {
        setChanges((old) => {
            const next = new Map(old);
            if (char === read?.content?.glyphs[index]?.char) next.delete(index);
            else next.set(index, char);
            return next;
        });
    }

    const problem = fontProblemText(font);
    const content = read?.content ?? null;
    const blank = [...changes.values()].includes("");
    return (
        <aside className="model-detail" aria-label="字模详情" data-testid="font-detail">
            <h3>{font.name}</h3>
            {problem !== null && <p className="error">{problem}</p>}
            <dl className="facts">
                <dt>教过</dt>
                <dd>
                    {font.chars.length} 种字，{font.glyphs} 个样子
                </dd>
                <dt>用在工位</dt>
                <dd>{font.used_by.length === 0 ? "没有在用" : font.used_by.join("、")}</dd>
                <dt>文件</dt>
                <dd className="model-path">{font.path}</dd>
            </dl>
            {canEdit && content !== null && (
                <p className="param-note">
                    教新的字：在流程里选中“读文字（教字模）”，点“教字模…”。教错的在这里改，教坏的去掉。
                    {font.used_by.length > 0 && "改了以后，正在运行的工位停下来再开始才用上。"}
                </p>
            )}
            {content !== null && (
                <div className="font-glyphs">
                    {glyphGroups(content.glyphs).map(({ char, entries }) => (
                        <ul key={char} className="teach-chars" aria-label={`“${char}”的样子`}>
                            {entries.map(({ index, glyph }) => {
                                const now = changes.has(index) ? changes.get(index) : char;
                                const removed = now === null;
                                return (
                                    <li key={index} className={removed ? undefined : "picked"}>
                                        <GlyphImage glyph={glyph} />
                                        {canEdit && !removed ? (
                                            <CharInput
                                                text={now ?? ""}
                                                label={`第 ${index + 1} 个样子是什么字`}
                                                onChange={(text) => change(index, text)}
                                            />
                                        ) : (
                                            <span className="glyph-char">{char}</span>
                                        )}
                                        {canEdit && (
                                            <button
                                                type="button"
                                                onClick={() => change(index, removed ? char : null)}
                                            >
                                                {removed ? "留着" : "去掉"}
                                            </button>
                                        )}
                                    </li>
                                );
                            })}
                        </ul>
                    ))}
                </div>
            )}
            {dirty && stale && (
                <p className="error" role="status">
                    别人刚改过这个文件，你的改动存不进去了：点“不要改动”，看过新的再改。
                </p>
            )}
            {error !== null && (
                <p className="error" role="alert" data-testid="font-error">
                    {error}
                </p>
            )}
            {canEdit && dirty && (
                <div className="actions">
                    <button
                        type="button"
                        className="primary"
                        disabled={busy || stale || blank}
                        title={blank ? "有的样子没写是什么字" : undefined}
                        onClick={() => void run(save)}
                    >
                        存 {changes.size} 处改动
                    </button>
                    <button type="button" disabled={busy} onClick={() => setChanges(NO_CHANGES)}>
                        不要改动
                    </button>
                </div>
            )}
            {canEdit && !dirty && (
                <div className="actions">
                    <button
                        type="button"
                        disabled={busy || content === null}
                        onClick={() =>
                            saveBlob(
                                new Blob([JSON.stringify(content)], { type: "application/json" }),
                                `${font.name}.json`,
                            )
                        }
                    >
                        下载
                    </button>
                    <button
                        type="button"
                        className="danger"
                        disabled={busy || font.used_by.length > 0}
                        title={font.used_by.length > 0 ? "还有流程在用，不能删" : undefined}
                        onClick={() => setConfirming(true)}
                    >
                        删除
                    </button>
                </div>
            )}
            {confirming && (
                <ConfirmDialog
                    title={`删除字模“${font.name}”？`}
                    message="数据目录的 backups 里会留一份。"
                    confirmText="删除"
                    onCancel={() => setConfirming(false)}
                    onConfirm={() => {
                        setConfirming(false);
                        void run(async () => {
                            await api.deleteFont(font.name);
                            onDeleted();
                        });
                    }}
                />
            )}
        </aside>
    );
}

export function FontsView({ canEdit }: { canEdit: boolean }) {
    const { items: fonts, error, reload } = useFonts();
    const [selected, setSelected] = useState<string | null>(null);
    const [importing, setImporting] = useState(false);
    const current = fonts?.find((f) => f.name === selected);

    return (
        <section className="models-view">
            <header>
                <h2>字模库</h2>
                {canEdit && (
                    <button
                        type="button"
                        className="primary"
                        disabled={fonts === null}
                        onClick={() => setImporting(true)}
                    >
                        导入字模
                    </button>
                )}
            </header>
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                    <button type="button" onClick={reload}>
                        再读一次
                    </button>
                </p>
            )}
            {fonts === null && error === null && <p className="placeholder">正在读字模库…</p>}
            {fonts !== null && fonts.length === 0 && (
                <p className="placeholder" data-testid="no-fonts">
                    还没有字模。在流程里加“读文字（教字模）”，用一张图教它每个字长什么样。
                </p>
            )}
            {fonts !== null && fonts.length > 0 && (
                <div className="models-body">
                    <div className="model-list">
                        <table data-testid="fonts">
                            <thead>
                                <tr>
                                    <th>名字</th>
                                    <th>教过的字</th>
                                    <th>样子</th>
                                    <th>用在工位</th>
                                    <th>大小</th>
                                    <th>日期</th>
                                </tr>
                            </thead>
                            <tbody>
                                {fonts.map((f) => (
                                    <tr
                                        key={f.name}
                                        className={f.name === selected ? "selected" : undefined}
                                        onClick={() => setSelected(f.name)}
                                    >
                                        <td>
                                            <button
                                                type="button"
                                                className="model-name"
                                                aria-pressed={f.name === selected}
                                            >
                                                {f.name}
                                            </button>
                                            {f.problem !== null && (
                                                <span
                                                    className="model-broken"
                                                    title={fontProblemText(f) ?? ""}
                                                >
                                                    用不了
                                                </span>
                                            )}
                                        </td>
                                        <td className="font-chars" title={f.chars.join("")}>
                                            {f.chars.join("") || "—"}
                                        </td>
                                        <td>{f.glyphs}</td>
                                        <td>{f.used_by.join("、") || "—"}</td>
                                        <td>{sizeText(f.size_bytes)}</td>
                                        <td title={timeText(f.time)}>
                                            {timeText(f.time).slice(0, 10)}
                                        </td>
                                    </tr>
                                ))}
                            </tbody>
                        </table>
                    </div>
                    {current !== undefined ? (
                        <FontPanel
                            key={current.name}
                            font={current}
                            canEdit={canEdit}
                            onDeleted={() => {
                                setSelected(null);
                                reload();
                            }}
                        />
                    ) : (
                        <p className="placeholder model-detail">点一个字模，在这里看教过的字。</p>
                    )}
                </div>
            )}
            {importing && fonts !== null && (
                <ImportFontDialog
                    fonts={fonts}
                    onCancel={() => setImporting(false)}
                    onDone={(font) => {
                        setImporting(false);
                        setSelected(font.name);
                        reload();
                    }}
                />
            )}
        </section>
    );
}
