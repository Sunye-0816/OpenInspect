// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页：铺满窗口。左边选图，中间画，右边是类别和这张图里的目标。改过就自动存，翻到下一张不用按保存。
// 快捷键写在按钮的提示里和最下面一行。

import {
    type KeyboardEvent,
    useCallback,
    useEffect,
    useLayoutEffect,
    useMemo,
    useRef,
    useState,
} from "react";
import { api } from "../api/client";
import { ApiError } from "../api/errors";
import type { DatasetImages, LabelObject } from "../api/types";
import { ConfirmDialog } from "./ConfirmDialog";
import { type History, redo, undo } from "../flow/history";
import { AnnotateCanvas, type Tool } from "./AnnotateCanvas";
import { type ClassEdit, AnnotateClasses } from "./AnnotateClasses";
import { classColor } from "../annotate/drawLabels";
import {
    applySaved,
    type ImageFilter,
    marksState,
    sortImages,
    stepImage,
} from "../annotate/imageList";
import { AnnotateImages } from "./AnnotateImages";
import { AssistantPanel } from "./AssistantPanel";
import { AssistBar } from "./AssistBar";
import { ImageSource } from "../annotate/imageSource";
import type { Marks } from "../annotate/labelSaver";
import { makePolygon } from "../annotate/shapes";
import { useAssist } from "../annotate/useAssist";
import { errorText, useImageLabels } from "../annotate/useImageLabels";
import { useCanvasView } from "../annotate/useView";
import { useLatestJob } from "../trainingJob";
import "../annotate.css";

const TOOLS: { id: Tool; text: string; key: string; hint: string }[] = [
    {
        id: "select",
        text: "选择",
        key: "V",
        hint: "点一个目标选中它：拖动挪位置，拖白点改形状，双击轮廓上的点去掉它，Delete 删掉整个，数字键改类别。",
    },
    {
        id: "box",
        text: "画框",
        key: "B",
        hint: "从目标的一个角拖到对角，画完接着画下一个；画之前按数字键换类别。",
    },
    {
        id: "polygon",
        text: "画轮廓",
        key: "P",
        hint: "沿着目标的边一个点一个点地点，回车、双击或者点回第一个点收尾，右键退回一个点，Esc 不画了。",
    },
    {
        id: "assist",
        text: "点选",
        key: "S",
        hint: "点一下目标，助手画出轮廓：少了再点一下补上，多了用右键（或按住 Alt）点掉，也能拖一个框住它；回车收下，Esc 不要了。目标小就先放大再点，轮廓更准。",
    },
    {
        id: "find",
        text: "找相同",
        key: "F",
        hint: "拖一个框住一个目标，助手把这张图里一样的都找出来：点一下去掉找错的，漏得多就再框一个样子；回车全部收下，Esc 不要了。",
    },
];

interface Props {
    dataset: string;
    first?: string; // 先打开哪张；没写、不在了就从等着确认的、没标的开始
    onClose(): void;
}

export function AnnotatePage({ dataset, first, onClose }: Props) {
    const dialog = useRef<HTMLDialogElement>(null);
    const canvas = useRef<HTMLDivElement>(null);
    const source = useMemo(() => new ImageSource(dataset), [dataset]);
    const [listing, setListing] = useState<DatasetImages | null>(null);
    const [filter, setFilter] = useState<ImageFilter>("all");
    const [path, setPath] = useState<string | null>(null);
    const [pageError, setPageError] = useState<string | null>(null);
    const [tool, setTool] = useState<Tool>("select");
    const [chosen, setChosen] = useState<number | null>(null);
    const [selected, setSelected] = useState<number | null>(null);
    const [draft, setDraft] = useState<readonly number[]>([]);
    const [panning, setPanning] = useState(false);
    const [leaving, setLeaving] = useState(false);
    const turning = useRef(false);
    const onSaved = useCallback(
        (saved: string, before: Marks, after: Marks) =>
            setListing((l) => l && applySaved(l, saved, before, after)),
        [],
    );
    const image = useImageLabels(source, dataset, path, onSaved);
    const { bitmap, history, saving } = image;
    const error = image.error ?? pageError;
    const view = useCanvasView(bitmap);

    const marks = history.present;
    const suggested = marks.suggested !== undefined;
    const classes = useMemo(() => listing?.classes ?? [], [listing]);
    const names = useMemo(() => new Map(classes.map((c) => [c.id, c.name])), [classes]);
    // 选的类别删掉了，或者还没选过，就用第一个。
    const classId = classes.find((c) => c.id === chosen)?.id ?? classes[0]?.id ?? null;

    useLayoutEffect(() => {
        const d = dialog.current;
        if (d === null) return;
        if (!d.open) d.showModal();
        return () => d.close();
    }, []);

    async function readListing(): Promise<DatasetImages> {
        const list = sortImages(await api.datasetImages(dataset));
        setListing(list);
        return list;
    }

    useEffect(() => {
        let cancelled = false;
        api.datasetImages(dataset).then(
            (r) => {
                if (cancelled) return;
                const list = sortImages(r);
                setListing(list);
                setPath(
                    list.images.find((i) => i.path === first && i.state !== "missing")?.path ??
                        stepImage(list.images, "suggested", null, 1) ??
                        stepImage(list.images, "unlabeled", null, 1) ??
                        stepImage(list.images, "all", null, 1),
                );
            },
            (e: unknown) => {
                if (!cancelled) setPageError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [dataset, first]);

    useEffect(() => {
        setSelected(null);
        setDraft([]);
        setPageError(null);
    }, [path]);

    // 提前取下一张。
    const next = listing === null ? null : stepImage(listing.images, filter, path, 1);
    useEffect(() => {
        if (bitmap !== null && next !== null) source.prepare(next);
    }, [bitmap, next, source]);

    const target = { dataset, path, image: bitmap, next };
    const assist = useAssist(tool, classId, target, view, marks.objects);

    // 开着标注页时，后台的自动标做完了：列表重新读，这张还空着就把标出来的拿来。
    const { job } = useLatestJob();
    const mine = job?.kind === "prelabel" && job.request["dataset"] === dataset;
    const finished = mine && job.state === "done" ? job.id : null;
    const known = useRef(finished);
    const untouched = marksState(marks) === "unlabeled" && !assist.pending && draft.length === 0;
    useEffect(() => {
        if (finished === known.current) return;
        known.current = finished;
        if (finished === null) return;
        readListing().then(
            () => {
                if (untouched) image.reload();
            },
            (e: unknown) => setPageError(errorText(e)),
        );
    });

    // 先把这张存好再做别的；没存上返回 false，留在这张。
    async function settled(): Promise<boolean> {
        if (turning.current) return false;
        turning.current = true;
        try {
            return await image.flush();
        } finally {
            turning.current = false;
        }
    }

    async function open(to: string | null) {
        if (to !== null && to !== path && (await settled())) setPath(to);
    }

    async function close() {
        if (await settled()) onClose();
        else setLeaving(true);
    }

    function travel(to: History<Marks>) {
        setSelected(null);
        image.travel(to);
    }

    function setObjects(objects: LabelObject[]) {
        image.change({ objects, none: false });
    }

    function add(object: LabelObject) {
        // 不选中它：接着按数字键是给下一个换类别。
        setObjects([...marks.objects, object]);
    }

    function replace(index: number, object: LabelObject) {
        setObjects(marks.objects.map((o, i) => (i === index ? object : o)));
    }

    function remove(index: number) {
        setObjects(marks.objects.filter((_, i) => i !== index));
        setSelected(null);
    }

    function choose(id: number) {
        setChosen(id);
        const object = selected === null ? undefined : marks.objects[selected];
        if (selected !== null && object !== undefined && object.class_id !== id) {
            replace(selected, { ...object, class_id: id });
        }
    }

    function finish() {
        setDraft([]);
        if (bitmap === null || classId === null) return;
        const object = makePolygon(classId, draft, bitmap);
        if (object !== null) add(object);
    }

    function accept() {
        if (assist.kept.length === 0 || assist.busy) return;
        setObjects([...marks.objects, ...assist.kept]);
        assist.clear();
        canvas.current?.focus();
    }

    // 自动标的都对，收下，到下一张等着确认的。
    function confirm() {
        if (marks.suggested === undefined || listing === null || bitmap === null) return;
        setObjects([...marks.objects]);
        canvas.current?.focus();
        void open(
            stepImage(listing.images, "suggested", path, 1) ??
                stepImage(listing.images, "suggested", null, 1),
        );
    }

    function pick(id: Tool) {
        setTool(id);
        setDraft([]);
        if (id !== "select") setSelected(null);
        canvas.current?.focus();
    }

    async function editClasses(edited: ClassEdit[], deleteObjects: boolean): Promise<boolean> {
        if (listing === null || !(await settled())) return false;
        setPageError(null);
        try {
            const saved = await api.putClasses(dataset, edited, deleteObjects, listing.revision);
            setListing((l) => l && { ...l, ...saved });
            if (edited.at(-1)?.id === null) setChosen(saved.classes.at(-1)?.id ?? null);
            if (deleteObjects) {
                await readListing();
                setSelected(null);
                image.reload();
            }
            return true;
        } catch (e) {
            const stale = e instanceof ApiError && [409, 412].includes(e.status);
            setPageError(stale ? "别人刚改过类别，已经重新读了，请再改一次" : errorText(e));
            if (stale) await readListing().catch(() => undefined);
            return false;
        }
    }

    function keyDown(e: KeyboardEvent) {
        const target = e.target as HTMLElement;
        if (target.closest("dialog") !== dialog.current) return;
        // 在输入框里打字、用键盘拖滑块时不当快捷键；滑块上的回车、Esc 还是收下、不要。连按两次 Esc 浏览器会硬
        // 关掉对话框，onCancel 挡不住，在这里挡。
        const slider = target.closest("input[type=range]") !== null;
        if (e.key === "Escape") e.preventDefault();
        if (slider ? !["Enter", "Escape"].includes(e.key) : target.closest("input, select")) return;
        const done = () => e.preventDefault();
        if (e.ctrlKey || e.metaKey) {
            if (e.code === "KeyZ") travel(e.shiftKey ? redo(history) : undo(history));
            else if (e.code === "KeyY") travel(redo(history));
            else return;
            return done();
        }
        if (e.altKey) return;
        // 数字、字母按键的位置认，开着中文输入法也管用。
        const digit = /^(?:Digit|Numpad)(\d)$/.exec(e.code)?.[1];
        const byKey = TOOLS.find((t) => e.code === `Key${t.key}`);
        const numbered = classes[Number(digit ?? 0) - 1];
        if (e.key === "Escape") {
            if (draft.length > 0) setDraft([]);
            else if (assist.pending) assist.clear();
            else if (selected !== null) setSelected(null);
            else setTool("select");
        } else if (e.key === "Enter" && draft.length > 0) finish();
        else if (e.key === "Enter" && assist.pending) accept();
        else if (e.key === "Enter" && suggested && !target.closest(".annotate-suggested")) {
            if (!e.repeat) confirm(); // 一直按着的不算，每张都要看过
        } else if (e.key === "Backspace" && draft.length > 0) setDraft(draft.slice(0, -2));
        else if (e.key === "Backspace" && assist.pending) assist.back();
        else if (e.key === "Delete" || e.key === "Backspace") {
            if (selected !== null) remove(selected);
        } else if (e.key === " " && target.closest("button") === null) setPanning(true);
        else if (e.key === "+" || e.key === "=") view.zoom(1.5);
        else if (e.key === "-") view.zoom(1 / 1.5);
        else if (digit === "0") view.fit();
        else if (numbered !== undefined) choose(numbered.id);
        else if (e.code === "KeyA" || e.key === "ArrowLeft") turn(-1);
        else if (e.code === "KeyD" || e.key === "ArrowRight") turn(1);
        else if (e.code === "KeyN") markNone();
        else if (byKey !== undefined) pick(byKey.id);
        else return;
        done();
    }

    const canMarkNone = bitmap !== null && (marks.objects.length === 0 || suggested);
    function markNone() {
        if (canMarkNone) image.change({ objects: [], none: !marks.none });
    }

    function turn(step: 1 | -1) {
        if (listing !== null) void open(stepImage(listing.images, filter, path, step));
    }

    const hint =
        classId === null
            ? "先在右边加一个类别，再到图上画。"
            : TOOLS.find((t) => t.id === tool)?.hint;
    const saveText = {
        saved: "已存",
        saving: "正在存…",
        conflict: "没存",
        offline: "没存上，正在重试",
        failed: "没存上",
    }[saving.state];
    return (
        <dialog
            ref={dialog}
            className="annotate"
            aria-label={`标注：${dataset}`}
            onCancel={(e) => e.preventDefault()}
            onClose={(e) => {
                if (e.target === dialog.current) onClose();
            }}
            onKeyDown={keyDown}
            onKeyUp={(e) => {
                if (e.key === " ") setPanning(false);
            }}
            onBlur={() => setPanning(false)}
        >
            <header className="annotate-bar">
                <strong>{dataset}</strong>
                <div role="group" aria-label="工具">
                    {TOOLS.map((t) => (
                        <button
                            key={t.id}
                            type="button"
                            aria-pressed={t.id === tool}
                            title={`键盘 ${t.key}`}
                            onClick={() => pick(t.id)}
                        >
                            {t.text}
                        </button>
                    ))}
                </div>
                <button
                    type="button"
                    aria-pressed={marks.none}
                    disabled={!canMarkNone}
                    title="确认这张是良品图，训练时用来减少误报（键盘 N）"
                    onClick={markNone}
                >
                    没有目标
                </button>
                <button
                    type="button"
                    disabled={history.past.length === 0}
                    title="Ctrl+Z"
                    onClick={() => travel(undo(history))}
                >
                    撤销
                </button>
                <button
                    type="button"
                    disabled={history.future.length === 0}
                    title="Ctrl+Y"
                    onClick={() => travel(redo(history))}
                >
                    重做
                </button>
                <button type="button" title="键盘 0" onClick={view.fit}>
                    适应窗口
                </button>
                <button type="button" title="键盘 A" onClick={() => turn(-1)}>
                    上一张
                </button>
                <button type="button" title="键盘 D" onClick={() => turn(1)}>
                    下一张
                </button>
                <span
                    className={`annotate-saved ${saving.state}`}
                    role="status"
                    data-testid="annotate-saved"
                >
                    {bitmap !== null && saveText}
                </span>
                <button type="button" className="primary" onClick={() => void close()}>
                    完成
                </button>
            </header>
            {(error !== null || "message" in saving) && (
                <p className="annotate-notice" role="alert">
                    {error ?? ("message" in saving ? `这张图没存上：${saving.message}` : "")}
                    {saving.state === "failed" && (
                        <button type="button" onClick={() => void image.flush()}>
                            再存一次
                        </button>
                    )}
                </p>
            )}
            {saving.state === "conflict" && (
                <p className="annotate-notice" role="alert">
                    别人刚改过这张图，你的改动还没存。
                    <button type="button" onClick={image.overwrite}>
                        用我的
                    </button>
                    <button
                        type="button"
                        onClick={() => {
                            image.discard();
                            setSelected(null);
                            image.reload();
                        }}
                    >
                        用别人的
                    </button>
                </p>
            )}
            {suggested && bitmap !== null && (
                <p className="annotate-suggested" data-testid="annotate-suggested">
                    自动标出 {marks.objects.length}{" "}
                    个目标，还没确认。都对就按回车；不对的直接改，改过就算确认了。
                    <button type="button" className="primary" onClick={confirm}>
                        确认，看下一张
                    </button>
                    <button
                        type="button"
                        onClick={() => {
                            setSelected(null);
                            setObjects([]);
                            canvas.current?.focus();
                        }}
                    >
                        都不要
                    </button>
                </p>
            )}
            <div className="annotate-body">
                <AnnotateImages
                    images={listing?.images ?? []}
                    filter={filter}
                    current={path}
                    onFilter={setFilter}
                    onOpen={(p) => void open(p)}
                />
                <div className="annotate-stage">
                    <AnnotateCanvas
                        ref={canvas}
                        bitmap={bitmap}
                        view={view}
                        objects={marks.objects}
                        suggested={marks.suggested}
                        names={names}
                        tool={tool}
                        classId={classId}
                        selected={selected}
                        draft={draft}
                        assist={assist.scene}
                        panning={panning}
                        onSelect={setSelected}
                        onAdd={add}
                        onChange={replace}
                        onDraft={setDraft}
                        onFinish={finish}
                        onPoint={assist.point}
                        onPromptBox={assist.box}
                    />
                    {assist.pending && <AssistBar assist={assist} onAccept={accept} />}
                </div>
                <aside className="annotate-side">
                    {assist.tool !== null && <AssistantPanel assist={assist} />}
                    <AnnotateClasses
                        classes={classes}
                        current={classId}
                        onChoose={choose}
                        onEdit={editClasses}
                    />
                    <section className="annotate-objects" aria-label="这张图里的目标">
                        <h3>这张图里的目标（{marks.objects.length}）</h3>
                        <ul>
                            {marks.objects.map((o, i) => (
                                <li key={i}>
                                    <button
                                        type="button"
                                        className="annotate-class"
                                        aria-pressed={i === selected}
                                        onClick={() => {
                                            setTool("select");
                                            setSelected(i);
                                        }}
                                    >
                                        <i style={{ background: classColor(o.class_id) }} />
                                        <span>{names.get(o.class_id)}</span>
                                        <small>
                                            {marks.suggested !== undefined &&
                                                `${Math.round((marks.suggested[i] ?? 0) * 100)}% `}
                                            {o.polygons.length > 0 ? "轮廓" : "框"}
                                        </small>
                                    </button>
                                    <button
                                        type="button"
                                        aria-label={`删除第 ${i + 1} 个目标`}
                                        onClick={() => remove(i)}
                                    >
                                        删
                                    </button>
                                </li>
                            ))}
                        </ul>
                    </section>
                </aside>
            </div>
            <footer className="annotate-hint">
                {hint} 滚轮缩放，按住空格拖动挪图；A、D 翻图。
            </footer>
            {leaving && (
                <ConfirmDialog
                    title="这张图的改动还没存上"
                    message="现在关掉会丢掉这张图没存上的改动，别的图不受影响。"
                    confirmText="不要了，关掉"
                    onCancel={() => setLeaving(false)}
                    onConfirm={() => {
                        image.discard();
                        onClose();
                    }}
                />
            )}
        </dialog>
    );
}
