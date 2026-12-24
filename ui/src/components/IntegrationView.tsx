// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “对接”页（接口文档 3.16）：OPC UA 和 MES 现在的状态，谁都能看；设置只有管理员能改，存了马上生效，不用停检测。
// 请求头的值（口令）存进去以后读不出来，只显示“已保存”。

import { type ReactNode, useCallback, useEffect, useId, useMemo, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { IntegrationConfig, IntegrationState, MesTestResult } from "../api/types";
import { type IntegrationItem, integrationItems } from "../integration";
import "../integration.css";
import {
    type Anonymous,
    contentOf,
    EMPTY_FORM,
    type EqualsType,
    formOf,
    type FormProblems,
    formProblems,
    type HeaderField,
    type IntegrationForm,
    keepsSaved,
    type ListenMode,
    sameForm,
    testContentOf,
    testProblems,
} from "../integrationForm";
import { timeText } from "../text";
import { useIntegration } from "../useIntegration";
import { ConfirmDialog } from "./ConfirmDialog";

interface Props {
    isAdmin: boolean;
    authPaused: boolean; // 登录失效，改动留着，等重新登录
    reloadKey: number; // 重新连上服务、有人改了对接设置就加一
    // 有没有没保存的改动（离开这一页时要确认）。
    onDirtyChange(dirty: boolean): void;
}

function errorText(e: unknown): string {
    return e instanceof ApiError ? describeError(e) : String(e);
}

// 400 的说明写着是哪个键，界面没挑出来的错靠它找。
function rejectedText(what: string, e: unknown): string {
    const detail = e instanceof ApiError && e.status === 400 ? `（${e.message}）` : "";
    return `${what}：${errorText(e)}${detail}`;
}

function StatusLine({ item, children }: { item: IntegrationItem | null; children?: ReactNode }) {
    return (
        <div className="link-status" data-testid={`status-${item?.key ?? "off"}`}>
            <p className={`link-state ${item === null ? "" : `integration-${item.level}`}`}>
                {item === null ? "没打开" : item.text}
            </p>
            {item !== null && item.detail !== "" && item.level !== "ok" && (
                <p className="link-detail">{item.detail}</p>
            )}
            {children}
        </div>
    );
}

function OpcUaStatus({ state }: { state: IntegrationState }) {
    const item = integrationItems(state).find((i) => i.key === "opcua") ?? null;
    return (
        <StatusLine item={item}>
            {state.opcua !== null && <p className="link-detail">地址 {state.opcua.endpoint}</p>}
        </StatusLine>
    );
}

function MesStatus({ state }: { state: IntegrationState }) {
    const item = integrationItems(state).find((i) => i.key === "mes") ?? null;
    const { mes } = state;
    return (
        <StatusLine item={item}>
            {mes !== null && (
                <p className="link-detail">
                    发到 {mes.url}，收下 {mes.sent} 条
                    {mes.last_sent_at !== null && `，最近一条 ${timeText(mes.last_sent_at)}`}
                </p>
            )}
        </StatusLine>
    );
}

// 一格：名字、输入框、说明；填错时说明换成错在哪。
function Field(props: {
    label: string;
    note?: string;
    problem?: string;
    children(id: string, describedBy: string | undefined): ReactNode;
}) {
    const id = useId();
    const note = props.problem ?? props.note;
    return (
        <div className={`link-field${props.problem === undefined ? "" : " problem"}`}>
            <label htmlFor={id}>{props.label}</label>
            {props.children(id, note === undefined ? undefined : `${id}-note`)}
            {note !== undefined && (
                <p id={`${id}-note`} className="link-note">
                    {note}
                </p>
            )}
        </div>
    );
}

function TextField(props: {
    label: string;
    value: string;
    note?: string;
    problem?: string;
    placeholder?: string;
    onChange(value: string): void;
}) {
    return (
        <Field label={props.label} note={props.note} problem={props.problem}>
            {(id, describedBy) => (
                <input
                    id={id}
                    type="text"
                    autoComplete="off"
                    spellCheck={false}
                    value={props.value}
                    placeholder={props.placeholder}
                    aria-invalid={props.problem !== undefined}
                    aria-describedby={describedBy}
                    onChange={(e) => props.onChange(e.target.value)}
                />
            )}
        </Field>
    );
}

function SelectField<T extends string>(props: {
    label: string;
    value: T;
    options: Readonly<Record<T, string>>;
    note?: string;
    onChange(value: T): void;
}) {
    return (
        <Field label={props.label} note={props.note}>
            {(id, describedBy) => (
                <select
                    id={id}
                    value={props.value}
                    aria-describedby={describedBy}
                    onChange={(e) => props.onChange(e.target.value as T)}
                >
                    {(Object.keys(props.options) as T[]).map((value) => (
                        <option key={value} value={value}>
                            {props.options[value]}
                        </option>
                    ))}
                </select>
            )}
        </Field>
    );
}

function Switch(props: { label: string; checked: boolean; onChange(checked: boolean): void }) {
    return (
        <label className="link-switch">
            <input
                type="checkbox"
                checked={props.checked}
                onChange={(e) => props.onChange(e.target.checked)}
            />
            {props.label}
        </label>
    );
}

const LISTEN_TEXT: Record<ListenMode, string> = {
    local: "只有这台电脑",
    all: "全部网口",
    address: "一个网口（填它的 IP）",
};

const ANONYMOUS_TEXT: Record<Anonymous, string> = {
    none: "不能连",
    read: "只能读",
    write: "能读，也能写工件编号",
};

const EQUALS_TEXT: Record<EqualsType, string> = {
    number: "数字",
    string: "文字",
    true: "true",
    false: "false",
    null: "null",
};

function OpcUaFields(props: {
    value: IntegrationForm["opcua"];
    problems: FormProblems;
    onChange(value: IntegrationForm["opcua"]): void;
}) {
    const { value, problems } = props;
    const set = (changes: Partial<IntegrationForm["opcua"]>) =>
        props.onChange({ ...value, ...changes });
    return (
        <>
            <Switch
                label="打开 OPC UA 服务器"
                checked={value.enabled}
                onChange={(enabled) => set({ enabled })}
            />
            <SelectField
                label="从哪里能连"
                value={value.listen}
                options={LISTEN_TEXT}
                note={
                    value.listen === "local"
                        ? "PLC 要连进来，选另外两种"
                        : "不加密，只在设备专用的网络里用"
                }
                onChange={(listen) => set({ listen })}
            />
            {value.listen === "address" && (
                <TextField
                    label="网口的 IP"
                    value={value.address}
                    problem={problems.address}
                    placeholder="192.168.1.10"
                    onChange={(address) => set({ address })}
                />
            )}
            <TextField
                label="端口"
                value={value.port}
                problem={problems.port}
                onChange={(port) => set({ port })}
            />
            <SelectField
                label="不登录的客户端"
                value={value.anonymous}
                options={ANONYMOUS_TEXT}
                note="登录用的账号和这个网页一样，工程师和管理员能写工件编号"
                onChange={(anonymous) => set({ anonymous })}
            />
            <TextField
                label="测量值数组的长度"
                value={value.maxMeasurements}
                problem={problems.maxMeasurements}
                note="PLC 里的数组也按这个长度建"
                onChange={(maxMeasurements) => set({ maxMeasurements })}
            />
        </>
    );
}

function HeaderRows(props: {
    headers: readonly HeaderField[];
    problems: FormProblems;
    onChange(headers: HeaderField[]): void;
}) {
    const { headers, problems } = props;
    const set = (index: number, changes: Partial<HeaderField>) =>
        props.onChange(headers.map((h, i) => (i === index ? { ...h, ...changes } : h)));
    return (
        <fieldset className="link-headers">
            <legend>请求头（口令放在这里）</legend>
            {headers.map((header, i) => {
                const wrong = problems[`headers.${i}.name`] ?? problems[`headers.${i}.value`];
                return (
                    <div className="link-header" key={i}>
                        <input
                            type="text"
                            autoComplete="off"
                            spellCheck={false}
                            aria-label={`第 ${i + 1} 个请求头的名字`}
                            aria-invalid={problems[`headers.${i}.name`] !== undefined}
                            placeholder="Authorization"
                            value={header.name}
                            onChange={(e) => set(i, { name: e.target.value })}
                        />
                        <input
                            type="text"
                            autoComplete="off"
                            spellCheck={false}
                            aria-label={`第 ${i + 1} 个请求头的值`}
                            aria-invalid={problems[`headers.${i}.value`] !== undefined}
                            placeholder={keepsSaved(header) ? "已保存，不改就空着" : "值"}
                            value={header.value}
                            onChange={(e) => set(i, { value: e.target.value })}
                        />
                        <button
                            type="button"
                            aria-label={`删掉第 ${i + 1} 个请求头`}
                            onClick={() => props.onChange(headers.filter((_, k) => k !== i))}
                        >
                            删掉
                        </button>
                        {wrong !== undefined && <p className="link-note">{wrong}</p>}
                    </div>
                );
            })}
            <button
                type="button"
                onClick={() => props.onChange([...headers, { name: "", value: "", saved: null }])}
            >
                加一个
            </button>
        </fieldset>
    );
}

function MesFields(props: {
    value: IntegrationForm["mes"];
    problems: FormProblems;
    onChange(value: IntegrationForm["mes"]): void;
}) {
    const { value, problems } = props;
    const set = (changes: Partial<IntegrationForm["mes"]>) =>
        props.onChange({ ...value, ...changes });
    return (
        <>
            <Switch
                label="把每件的结果发给 MES"
                checked={value.enabled}
                onChange={(enabled) => set({ enabled })}
            />
            <p className="link-note">关掉期间的结果留在记录里，再打开时补发。</p>
            <TextField
                label="地址"
                value={value.url}
                problem={problems.url}
                placeholder="http://192.168.1.50:8080/api/inspection"
                onChange={(url) => set({ url })}
            />
            <HeaderRows
                headers={value.headers}
                problems={problems}
                onChange={(headers) => set({ headers })}
            />
            <TextField
                label="一条最多等多久（毫秒）"
                value={value.timeoutMs}
                problem={problems.timeoutMs}
                onChange={(timeoutMs) => set({ timeoutMs })}
            />
            <Switch
                label="收没收下写在应答的正文里"
                checked={value.checkBody}
                onChange={(checkBody) => set({ checkBody })}
            />
            {value.checkBody && (
                <div className="link-success">
                    <TextField
                        label="看哪个值"
                        value={value.pointer}
                        problem={problems.pointer}
                        placeholder="/code"
                        onChange={(pointer) => set({ pointer })}
                    />
                    <SelectField
                        label="等于什么算收下"
                        value={value.equalsType}
                        options={EQUALS_TEXT}
                        onChange={(equalsType) => set({ equalsType })}
                    />
                    {(value.equalsType === "number" || value.equalsType === "string") && (
                        <TextField
                            label="值"
                            value={value.equals}
                            problem={problems.equals}
                            onChange={(equals) => set({ equals })}
                        />
                    )}
                </div>
            )}
        </>
    );
}

function TestResult({ result }: { result: MesTestResult }) {
    const text = {
        accepted: `MES 收下了，用了 ${result.elapsed_ms} 毫秒`,
        rejected: `连上了，但是 MES 不收：${result.message ?? ""}`,
        failed: `没发成：${result.message ?? ""}`,
    }[result.outcome];
    return (
        <p
            className={`link-result integration-${result.outcome === "accepted" ? "ok" : "error"}`}
            role="status"
            data-testid="mes-test-result"
        >
            {text}
        </p>
    );
}

type Busy = "save" | "test" | null;

export function IntegrationView({ isAdmin, authPaused, reloadKey, onDirtyChange }: Props) {
    const state = useIntegration(reloadKey, true);
    // 服务上的设置；管理员才读。
    const [config, setConfig] = useState<IntegrationConfig | null>(null);
    const [loadError, setLoadError] = useState<string | null>(null);
    const [form, setForm] = useState<IntegrationForm>(EMPTY_FORM);
    // 点过保存以后才标出填错的格子，之后边改边查。
    const [checked, setChecked] = useState<"all" | "mes" | null>(null);
    const [busy, setBusy] = useState<Busy>(null);
    const [message, setMessage] = useState<{ level: "ok" | "error"; text: string } | null>(null);
    const [stale, setStale] = useState(false); // 正在改，别人先存了
    const [askTest, setAskTest] = useState(false);
    const [testResult, setTestResult] = useState<MesTestResult | null>(null);

    const saved = useMemo(() => formOf(config?.content ?? null), [config]);
    const dirty = isAdmin && config !== null && !sameForm(form, saved);
    const problems =
        checked === "all" ? formProblems(form) : checked === "mes" ? testProblems(form) : {};
    const wrong = Object.keys(problems).length;

    useEffect(() => onDirtyChange(dirty), [dirty, onDirtyChange]);
    useEffect(() => () => onDirtyChange(false), [onDirtyChange]);

    const show = useCallback((next: IntegrationConfig) => {
        setConfig(next);
        setForm(formOf(next.content));
        setChecked(null);
        setStale(false);
        setTestResult(null);
    }, []);

    // 读服务上的设置。保存期间不读；读的时候开始保存了，读到的旧版本不要。
    const dirtyRef = useRef(dirty);
    dirtyRef.current = dirty;
    const revisionRef = useRef<string | null | undefined>(undefined);
    revisionRef.current = config === null ? undefined : config.revision;
    const saves = useRef(0);
    const load = useCallback(
        async (discard: boolean) => {
            const started = saves.current;
            try {
                const next = await api.integrationConfig();
                if (started !== saves.current) return;
                setLoadError(null);
                if (!discard && next.revision === revisionRef.current) return;
                if (!discard && dirtyRef.current) setStale(true);
                else show(next);
            } catch (e) {
                if (started === saves.current) setLoadError(errorText(e));
            }
        },
        [show],
    );
    const readable = isAdmin && !authPaused && busy !== "save";
    useEffect(() => {
        if (readable) void load(false);
    }, [readable, reloadKey, load]);

    function change(next: IntegrationForm) {
        if (next.mes !== form.mes) setTestResult(null);
        setForm(next);
        setMessage(null);
    }

    async function save() {
        setMessage(null);
        setChecked("all");
        if (config === null || Object.keys(formProblems(form)).length > 0) return;
        saves.current++;
        setBusy("save");
        const content = contentOf(form);
        try {
            const { revision } = await api.saveIntegrationConfig(content, config.revision);
            // 存进去的就是现在填的：口令换成“已保存”。
            show({ ...config, revision, content, problem: null });
            setMessage({ level: "ok", text: "已保存，已经生效" });
        } catch (e) {
            if (e instanceof ApiError && e.status === 412) setStale(true);
            else setMessage({ level: "error", text: rejectedText("没存上", e) });
        } finally {
            saves.current++;
            setBusy(null);
        }
    }

    function askToTest() {
        setMessage(null);
        setTestResult(null);
        setChecked("mes");
        if (Object.keys(testProblems(form)).length === 0) setAskTest(true);
    }

    async function test() {
        setAskTest(false);
        setBusy("test");
        try {
            setTestResult(await api.testMes(testContentOf(form)));
        } catch (e) {
            setMessage({ level: "error", text: rejectedText("测试消息没发", e) });
        } finally {
            setBusy(null);
        }
    }

    // 服务启动时读到的是坏的，后来文件改好了：没改动也能存，存了就打开。
    const broken = config?.problem?.message ?? state?.config_error ?? null;
    const locked = authPaused || busy !== null;
    const editable = isAdmin && config !== null;
    return (
        <section className="link-view">
            <div className="link-bar">
                <h2>对接</h2>
                {editable && (
                    <>
                        <span className="link-saved" role="status" data-testid="link-message">
                            {message !== null ? (
                                <span className={`integration-${message.level}`}>
                                    {message.text}
                                </span>
                            ) : wrong > 0 ? (
                                <span className="integration-error">有 {wrong} 处没填对</span>
                            ) : dirty ? (
                                "有改动还没保存"
                            ) : (
                                ""
                            )}
                        </span>
                        <button
                            type="button"
                            disabled={!dirty || locked}
                            onClick={() => {
                                if (stale) {
                                    void load(true);
                                    return;
                                }
                                change(saved);
                                setChecked(null);
                            }}
                        >
                            撤销改动
                        </button>
                        <button
                            type="button"
                            className="primary"
                            disabled={(!dirty && broken === null) || stale || locked}
                            onClick={() => void save()}
                        >
                            {busy === "save" ? "正在保存…" : "保存"}
                        </button>
                    </>
                )}
            </div>
            {!isAdmin && (
                <p className="link-hint" data-testid="admin-only">
                    改设置要用管理员账号登录。
                </p>
            )}
            {isAdmin && loadError !== null && (
                <p className="run-error" role="alert">
                    读不了对接设置：{loadError}
                </p>
            )}
            {broken !== null && (
                <p className="run-error" role="alert" data-testid="config-error">
                    integration.json 有错：{broken}。
                    {state?.config_error != null && "OPC UA 和 MES 都没打开。"}
                    {editable && "填好以后保存，就换成新的。"}
                </p>
            )}
            {stale && (
                <p className="run-error link-stale" role="alert" data-testid="link-stale">
                    别人刚改过对接设置，你的改动存不上。
                    <button type="button" onClick={() => void load(true)}>
                        丢掉我的改动，重新读
                    </button>
                </p>
            )}
            {editable && (
                <div className="link-device">
                    <TextField
                        label="设备名"
                        value={form.device}
                        problem={problems.device}
                        placeholder="AOI-01"
                        note="写进每条消息，几台设备连同一个 MES 时靠它分开"
                        onChange={(device) => change({ ...form, device })}
                    />
                </div>
            )}
            <div className="link-cards">
                <section className="link-card" aria-label="OPC UA">
                    <h3>OPC UA（PLC、SCADA 来读结果）</h3>
                    {state !== null && <OpcUaStatus state={state} />}
                    {editable && (
                        <fieldset className="link-fields" disabled={locked}>
                            <OpcUaFields
                                value={form.opcua}
                                problems={problems}
                                onChange={(opcua) => change({ ...form, opcua })}
                            />
                        </fieldset>
                    )}
                </section>
                <section className="link-card" aria-label="MES">
                    <h3>MES（每件的结果用 HTTP 发过去）</h3>
                    {state !== null && <MesStatus state={state} />}
                    {editable && (
                        <fieldset className="link-fields" disabled={locked}>
                            <MesFields
                                value={form.mes}
                                problems={problems}
                                onChange={(mes) => change({ ...form, mes })}
                            />
                            <div className="link-test">
                                <button type="button" onClick={askToTest}>
                                    {busy === "test" ? "正在等 MES 应答…" : "发一条测试消息"}
                                </button>
                                {testResult !== null && <TestResult result={testResult} />}
                            </div>
                        </fieldset>
                    )}
                </section>
            </div>
            {editable && (
                <p className="link-hint">
                    设置存在 {config.path}，每次保存前自动备份旧的。口令存进去以后不再显示。
                </p>
            )}
            {askTest && (
                <ConfirmDialog
                    title="发一条测试消息"
                    message={
                        `会真的给 ${form.mes.url.trim().split("?", 1)[0]} 发一条测试数据` +
                        "（工件编号 TEST，记录编号 0），先和 MES 工程师说好。用的是现在填的设置，不会保存。"
                    }
                    confirmText="发送"
                    danger={false}
                    onConfirm={() => void test()}
                    onCancel={() => setAskTest(false)}
                />
            )}
        </section>
    );
}
