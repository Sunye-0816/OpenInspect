// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页右上角的类别：点一个，之后画的都算它；加、改名、删。前九个能用数字键选。

import { type FormEvent, useState } from "react";
import type { LabelClass } from "../api/types";
import { ConfirmDialog } from "./ConfirmDialog";
import { classColor } from "../annotate/drawLabels";

export interface ClassEdit {
    id: number | null;
    name: string;
}

interface Props {
    classes: readonly LabelClass[];
    current: number | null;
    onChoose(id: number): void;
    // 整份换掉；deleteObjects：删掉的类别的目标一起删。存上了返回 true。
    onEdit(classes: ClassEdit[], deleteObjects: boolean): Promise<boolean>;
}

export function AnnotateClasses({ classes, current, onChoose, onEdit }: Props) {
    const [adding, setAdding] = useState("");
    const [renaming, setRenaming] = useState<ClassEdit | null>(null);
    const [deleting, setDeleting] = useState<LabelClass | null>(null);
    const [busy, setBusy] = useState(false);

    async function edit(next: ClassEdit[], deleteObjects = false): Promise<boolean> {
        setBusy(true);
        try {
            return await onEdit(next, deleteObjects);
        } finally {
            setBusy(false);
        }
    }

    async function add(e: FormEvent) {
        e.preventDefault();
        if (adding.trim() === "" || busy) return;
        if (await edit([...classes, { id: null, name: adding }])) setAdding("");
    }

    async function rename(e: FormEvent) {
        e.preventDefault();
        if (renaming === null || busy) return;
        const next = classes.map((c) => (c.id === renaming.id ? renaming : c));
        if (await edit(next)) setRenaming(null);
    }

    function remove(c: LabelClass, deleteObjects: boolean) {
        setDeleting(null);
        void edit(
            classes.filter((other) => other.id !== c.id),
            deleteObjects,
        );
    }

    return (
        <section className="annotate-classes" aria-label="类别">
            <h3>类别</h3>
            {classes.length === 0 && (
                <p className="param-note">先加一个类别，例如“划痕”，再到图上画。</p>
            )}
            <ul>
                {classes.map((c, i) =>
                    renaming?.id === c.id ? (
                        <li key={c.id}>
                            <form onSubmit={(e) => void rename(e)}>
                                <input
                                    type="text"
                                    aria-label="类别的新名字"
                                    autoFocus
                                    maxLength={64}
                                    value={renaming.name}
                                    onChange={(e) =>
                                        setRenaming({ id: c.id, name: e.target.value })
                                    }
                                    onKeyDown={(e) => {
                                        if (e.key !== "Escape") return;
                                        e.preventDefault();
                                        e.stopPropagation();
                                        setRenaming(null);
                                    }}
                                />
                                <button type="submit" disabled={busy}>
                                    好
                                </button>
                            </form>
                        </li>
                    ) : (
                        <li key={c.id}>
                            <button
                                type="button"
                                className="annotate-class"
                                aria-pressed={c.id === current}
                                title={i < 9 ? `键盘 ${i + 1}` : undefined}
                                onClick={() => onChoose(c.id)}
                            >
                                <i style={{ background: classColor(c.id) }} />
                                <span>{c.name}</span>
                                <small>{c.objects}</small>
                            </button>
                            <button
                                type="button"
                                disabled={busy}
                                aria-label={`给“${c.name}”改名`}
                                onClick={() => setRenaming({ id: c.id, name: c.name })}
                            >
                                改名
                            </button>
                            <button
                                type="button"
                                disabled={busy}
                                aria-label={`删除“${c.name}”`}
                                onClick={() => (c.objects > 0 ? setDeleting(c) : remove(c, false))}
                            >
                                删
                            </button>
                        </li>
                    ),
                )}
            </ul>
            <form onSubmit={(e) => void add(e)}>
                <input
                    type="text"
                    aria-label="新类别的名字"
                    placeholder="新类别的名字"
                    maxLength={64}
                    value={adding}
                    onChange={(e) => setAdding(e.target.value)}
                />
                <button type="submit" disabled={busy || adding.trim() === ""}>
                    加上
                </button>
            </form>
            {deleting !== null && (
                <ConfirmDialog
                    title={`删除类别“${deleting.name}”？`}
                    message={`所有图里标成它的 ${deleting.objects} 个目标会一起删掉，不能恢复。`}
                    confirmText="删除"
                    onCancel={() => setDeleting(null)}
                    onConfirm={() => remove(deleting, true)}
                />
            )}
        </section>
    );
}
