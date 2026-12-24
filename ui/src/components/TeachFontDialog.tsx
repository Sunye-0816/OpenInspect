// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 教字模：用试跑面板里选的图，把读字的区域里的字一个个分出来，写上图上是什么（一行对一行），每个字就对上了；
// 不对的单独改，不要的去掉，存进字模库的一个文件（新建或者加进已有的），节点的“字模文件”跟着指过去。
// 分字由算子做：试跑这个节点，teach 打开（接口文档 3.28）。

import { type FormEvent, useEffect, useMemo, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { FontContent, FontGlyph, FontInfo } from "../api/types";
import { useFonts } from "../fontList";
import {
    type FoundChar,
    foundLines,
    matchNote,
    newFont,
    sampleCounts,
    teachContent,
    teachLines,
    usualPicks,
} from "../flow/teach";
import { useTeachRun } from "../flow/useTeachRun";
import { modelNameError } from "../models";
import type { TryImage } from "../tryImages";
import "../fonts.css";
import { GlyphImage } from "./GlyphImage";
import { ModalDialog } from "./ModalDialog";
import { TeachImage } from "./TeachImage";

type Json = Record<string, unknown>;

// 存的时候别人刚改过：重新读一遍再加，最多试这么多次。
const SAVE_TRIES = 3;

interface Props {
    station: string;
    // 正在改的流程和要教的节点。
    content: Json;
    nodeId: string;
    image: TryImage;
    // 节点现在用的字模文件（字模库里的）；没有时为 null。
    current: string | null;
    onSaved(font: FontInfo): void;
    onCancel(): void;
}

// 手工改过的地方，按第几个字记；写的内容变了、分出来的字不一样了就不算了。
interface Edits {
    texts: ReadonlyMap<number, string>;
    picks: ReadonlyMap<number, boolean>;
}

const NO_EDITS: Edits = { texts: new Map(), picks: new Map() };

// 一个字的输入框：里面已经有字时，再打一个就换掉，光标在前在后都一样。用输入法时等选好了字再算。
function CharInput(props: { text: string; label: string; onChange(text: string): void }) {
    const [composing, setComposing] = useState<string | null>(null);
    const commit = (value: string) => {
        setComposing(null);
        const typed = [...value.replace(/\s/g, "")];
        const old = typed.indexOf(props.text);
        if (typed.length > 1 && old >= 0) typed.splice(old, 1);
        props.onChange(typed.at(-1) ?? "");
    };
    return (
        <input
            type="text"
            aria-label={props.label}
            value={composing ?? props.text}
            onChange={(e) => {
                if ((e.nativeEvent as InputEvent).isComposing) setComposing(e.target.value);
                else commit(e.target.value);
            }}
            onCompositionEnd={(e) => commit(e.currentTarget.value)}
            // 打完一个字顺手按回车，不能当成存。
            onKeyDown={(e) => {
                if (e.key === "Enter") e.preventDefault();
            }}
        />
    );
}

async function addGlyphs(name: string, glyphs: FontGlyph[]): Promise<FontInfo> {
    for (let left = SAVE_TRIES; ; left--) {
        const { font, content } = await api.font(name);
        if (content === null) throw new Error(`字模文件 ${name} 用不了，换一个或者新建`);
        try {
            const next: FontContent = { ...content, glyphs: [...content.glyphs, ...glyphs] };
            return (await api.saveFont(name, next, font.revision)).font;
        } catch (e) {
            const changed = e instanceof ApiError && e.reason === "revision_mismatch";
            if (!changed || left <= 1) throw e;
        }
    }
}

function saveErrorText(e: unknown): string {
    if (!(e instanceof ApiError)) return e instanceof Error ? e.message : String(e);
    if (e.reason === "file_exists") return "已经有同名的字模文件，换个名字，或者在上面选它";
    if (e.reason === "bad_font") return `${describeError(e)}（${e.message}）`;
    return describeError(e);
}

export function TeachFontDialog(props: Props) {
    const { station, content, nodeId, image, current, onSaved, onCancel } = props;
    const { items: fonts } = useFonts();
    const usable = (fonts ?? []).filter((f) => f.problem === null);
    // 存进哪个字模文件，null 是新建。
    const [target, setTarget] = useState(current);
    const font = usable.find((f) => f.name === target) ?? null;
    const [name, setName] = useState("");
    const [written, setWritten] = useState("");
    const [edits, setEdits] = useState(NO_EDITS);
    const [saving, setSaving] = useState(false);
    const [error, setError] = useState<string | null>(null);

    const fontPath = font?.path ?? "";
    const job = useMemo(() => {
        const expected = teachLines(written);
        return { content: teachContent(content, nodeId, fontPath, expected), expected };
    }, [content, nodeId, fontPath, written]);
    const run = useTeachRun(station, image.ref, job);
    const fresh = run.done?.job === job;
    const lines = useMemo((): FoundChar[][] => {
        if (run.done === null) return [];
        return foundLines(run.done.result, nodeId, run.done.job.expected) ?? [];
    }, [run.done, nodeId]);
    const chars = useMemo(() => lines.flat(), [lines]);
    // 只是换个文件存时，写的和分出来的都没变，手工改过的留着。
    const basis = useMemo(
        () =>
            JSON.stringify([
                run.done?.job.expected,
                lines.map((line) => line.map((c) => c.glyph.pixels)),
            ]),
        [run.done, lines],
    );
    useEffect(() => setEdits(NO_EDITS), [basis]);

    // 选的文件里每种字已经有几个样子。
    const [existing, setExisting] = useState<ReadonlyMap<string, number>>(new Map());
    useEffect(() => {
        setExisting(new Map());
        if (font === null) return;
        let cancelled = false;
        api.font(font.name).then(
            (r) => {
                if (!cancelled) setExisting(sampleCounts(r.content?.glyphs ?? []));
            },
            () => undefined, // 只是少了提示；存的时候还会再读。
        );
        return () => {
            cancelled = true;
        };
    }, [font?.name, font?.revision]);

    const texts = useMemo(
        () => chars.map((c, i) => edits.texts.get(i) ?? c.text),
        [chars, edits.texts],
    );
    const usual = useMemo(() => usualPicks(texts, existing), [texts, existing]);
    const picked = texts.map((text, i) => text !== "" && (edits.picks.get(i) ?? usual[i] ?? false));
    const count = picked.filter(Boolean).length;
    const note = matchNote(job.expected, lines);

    async function save(e: FormEvent) {
        e.preventDefault();
        if (saving || !fresh || count === 0) return;
        const wrong = font === null ? modelNameError(name) : null;
        if (wrong !== null) {
            setError(`名字${wrong}`);
            return;
        }
        const glyphs = chars.flatMap(({ glyph }, i) =>
            picked[i] === true ? [{ ...glyph, char: texts[i] ?? "" }] : [],
        );
        setSaving(true);
        setError(null);
        try {
            onSaved(
                font === null
                    ? (await api.saveFont(name, newFont(name, glyphs), null)).font
                    : await addGlyphs(font.name, glyphs),
            );
        } catch (err) {
            setError(saveErrorText(err));
            setSaving(false);
        }
    }

    let first = 0;
    const rows = lines.map((line) => {
        const start = first;
        first += line.length;
        return line.map((char, i) => ({ char, index: start + i }));
    });
    return (
        <ModalDialog title="教字模" className="teach-dialog" onCancel={onCancel}>
            <form onSubmit={(e) => void save(e)}>
                <p className="teach-hint">
                    用的是试跑面板里选的图：{image.title}。要换图先关掉这个窗口，在试跑面板里选。
                </p>
                <TeachImage station={station} image={image} chars={chars} texts={texts} />
                <label>
                    图上写的是什么（一行对一行，空格不算）
                    <textarea
                        rows={2}
                        value={written}
                        spellCheck={false}
                        autoFocus
                        onChange={(e) => setWritten(e.target.value)}
                        data-testid="teach-text"
                    />
                </label>
                {run.error !== null ? (
                    <p className="error" role="alert" data-testid="teach-run-error">
                        {run.error}{" "}
                        <button type="button" className="link" onClick={run.retry}>
                            再试一次
                        </button>
                    </p>
                ) : (
                    <p
                        className={
                            fresh && !note.ok && job.expected.length > 0 ? "error" : undefined
                        }
                        role="status"
                        data-testid="teach-note"
                    >
                        {fresh ? note.text : "正在分字…"}
                    </p>
                )}
                {rows.map((row, r) => (
                    <ul key={r} className="teach-chars" aria-label={`第 ${r + 1} 行的字`}>
                        {row.map(({ char, index }) => {
                            const text = texts[index] ?? "";
                            const taught = existing.get(text) ?? 0;
                            return (
                                <li key={index} className={picked[index] ? "picked" : undefined}>
                                    <GlyphImage glyph={char.glyph} />
                                    <CharInput
                                        text={text}
                                        label={`第 ${index + 1} 个字是什么`}
                                        onChange={(value) =>
                                            setEdits((old) => ({
                                                ...old,
                                                texts: new Map(old.texts).set(index, value),
                                            }))
                                        }
                                    />
                                    <label
                                        title={
                                            taught > 0
                                                ? `这个文件里“${text}”已经有 ${taught} 个样子`
                                                : undefined
                                        }
                                    >
                                        <input
                                            type="checkbox"
                                            checked={picked[index]}
                                            disabled={text === ""}
                                            onChange={(e) => {
                                                const on = e.target.checked;
                                                setEdits((old) => ({
                                                    ...old,
                                                    picks: new Map(old.picks).set(index, on),
                                                }));
                                            }}
                                        />
                                        存{taught > 0 && `（有${taught}）`}
                                    </label>
                                </li>
                            );
                        })}
                    </ul>
                ))}
                <div className="teach-target">
                    <label>
                        存到
                        <select
                            value={font?.name ?? ""}
                            onChange={(e) => setTarget(e.target.value || null)}
                        >
                            <option value="">新建一个字模文件</option>
                            {usable.map((f) => (
                                <option key={f.name} value={f.name}>
                                    {f.name}
                                </option>
                            ))}
                        </select>
                    </label>
                    {font === null && (
                        <label>
                            名字
                            <input
                                type="text"
                                value={name}
                                placeholder="例如：3 号线喷码机"
                                onChange={(e) => setName(e.target.value)}
                            />
                        </label>
                    )}
                </div>
                {error !== null && (
                    <p className="error" role="alert" data-testid="teach-error">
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
                        disabled={saving || !fresh || count === 0}
                    >
                        {saving ? "正在存…" : `存 ${count} 个字`}
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}
