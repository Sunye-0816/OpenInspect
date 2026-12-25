// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “对接”页（接口文档 3.16）：OPC UA、MES 和 PLC 触发拍照现在的状态，谁都能看；设置只有管理员能改，存了马上生效，不用停检测。
// 请求头的值（口令）存进去以后读不出来，只显示“已保存”。网页加密（3.29）也在这一页，自己保存，见 WebEncryption.tsx。

import { type ReactNode, useCallback, useEffect, useMemo, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type {
    IntegrationConfig,
    IntegrationState,
    MesTestResult,
    PlcStation,
    StationRun,
} from "../api/types";
import { type IntegrationItem, integrationItems } from "../integration";
import "../encryption.css";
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
    plcRegisters,
    type Security,
    sameForm,
    testContentOf,
    testProblems,
    usesTls,
} from "../integrationForm";
import { timeText } from "../text";
import { useHttps } from "../useHttps";
import { useIntegration } from "../useIntegration";
import { ConfirmDialog } from "./ConfirmDialog";
import { SelectField, Switch, TextField } from "./LinkFields";
import { MesCertificateDialog } from "./MesCertificateDialog";
import { OpcUaTrustDialog } from "./OpcUaTrustDialog";
import { WebEncryption } from "./WebEncryption";

interface Props {
    isAdmin: boolean;
    local: boolean; // 页面是在工控机上打开的
    stations: readonly StationRun[] | null; // 工位文件里的工位；还没读到时为 null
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

// 告诉 PLC 的结果（docs/io-plc-trigger.md）。
const PLC_RESULT_TEXT = [
    "没有判定",
    "OK",
    "NG",
    "流程出错",
    "没拍：没在运行、相机没连上或者拍照方式不对",
    "没拍：上一件还没做完",
    "拍了，没收到图",
];

function plcResultText(s: PlcStation): string {
    if (s.number === null) return "—";
    if (s.number === 0) return "等触发号";
    if (s.done !== s.number) return s.captured === s.number ? "拍完了，正在检测" : "正在拍";
    return PLC_RESULT_TEXT[s.result] ?? String(s.result);
}

function PlcStatus({ state }: { state: IntegrationState }) {
    const item = integrationItems(state).find((i) => i.key === "plc") ?? null;
    const { plc } = state;
    return (
        <StatusLine item={item}>
            {plc !== null && (
                <>
                    <p className="link-detail">地址 {plc.address}</p>
                    <table className="plc-stations" data-testid="plc-stations">
                        <thead>
                            <tr>
                                <th>工位</th>
                                <th>触发号</th>
                                <th>做完的</th>
                                <th>结果</th>
                                <th>时间</th>
                            </tr>
                        </thead>
                        <tbody>
                            {plc.stations.map((s) => (
                                <tr key={s.station}>
                                    <td>{s.station}</td>
                                    <td>{s.number ?? "—"}</td>
                                    <td>{s.done}</td>
                                    <td>{plcResultText(s)}</td>
                                    <td>{s.time === null ? "—" : timeText(s.time).slice(11)}</td>
                                </tr>
                            ))}
                        </tbody>
                    </table>
                </>
            )}
        </StatusLine>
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
    write: "能读，也能写工件编号、触发拍照",
};

const EQUALS_TEXT: Record<EqualsType, string> = {
    number: "数字",
    string: "文字",
    true: "true",
    false: "false",
    null: "null",
};

const SECURITY_TEXT: Record<Security, string> = {
    none: "不加密",
    optional: "加密和不加密的都能连",
    required: "只有加密的能连",
};

const HTTPS_POLL_MS = 5000;

function OpcUaFields(props: {
    value: IntegrationForm["opcua"];
    tls: boolean; // 这个版本带加密
    rejected: number; // 等着信任的客户端
    certificates: boolean; // 存着的设置打开了加密：已经有证书和名单
    problems: FormProblems;
    onChange(value: IntegrationForm["opcua"]): void;
    onTrust(): void;
}) {
    const { value, tls, rejected, certificates, problems, onTrust } = props;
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
                        : value.security === "none"
                          ? "不加密时，只在设备专用的网络里用"
                          : undefined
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
                note="登录用的账号和这个网页一样，工程师和管理员能写工件编号、触发拍照"
                onChange={(anonymous) => set({ anonymous })}
            />
            <TextField
                label="测量值数组的长度"
                value={value.maxMeasurements}
                problem={problems.maxMeasurements}
                note="PLC 里的数组也按这个长度建"
                onChange={(maxMeasurements) => set({ maxMeasurements })}
            />
            {(tls || value.security !== "none") && (
                <SelectField
                    label="加密"
                    value={value.security}
                    options={SECURITY_TEXT}
                    problem={problems.security}
                    note={
                        value.security === "none"
                            ? undefined
                            : value.trustAnyClient
                              ? "加密的客户端什么证书都收，不认是谁"
                              : "加密的客户端第一次来连会被拒绝，信任它的证书以后才能连"
                    }
                    onChange={(security) => set({ security })}
                />
            )}
            {value.security !== "none" && (
                <Switch
                    label="什么证书都收（只加密，不认是谁）"
                    checked={value.trustAnyClient}
                    onChange={(trustAnyClient) => set({ trustAnyClient })}
                />
            )}
            {certificates && (
                <div className="link-test">
                    <button type="button" onClick={onTrust}>
                        证书和信任的客户端…
                    </button>
                    {rejected > 0 && (
                        <p className="link-result integration-warn" data-testid="opcua-rejected">
                            有 {rejected} 个客户端来连过，证书还没信任
                        </p>
                    )}
                </div>
            )}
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
    tls: boolean; // 这个版本带加密
    problems: FormProblems;
    onChange(value: IntegrationForm["mes"]): void;
    onCertificate(): void;
}) {
    const { value, tls, problems, onCertificate } = props;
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
            {tls && usesTls(value.url) && (
                <div className="link-test" data-testid="mes-certificate-choice">
                    <p className="link-result">
                        {value.certificate === ""
                            ? "MES 的证书：按这台电脑信任的证书机构检查"
                            : "MES 的证书：只认选好的那一张"}
                    </p>
                    <button
                        type="button"
                        disabled={problems.url !== undefined}
                        onClick={onCertificate}
                    >
                        看 MES 的证书…
                    </button>
                    {value.certificate !== "" && (
                        <button type="button" onClick={() => set({ certificate: "" })}>
                            改回按证书机构检查
                        </button>
                    )}
                </div>
            )}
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

// 哪些工位由 PLC 触发。勾上的排在后面，不动前面工位的寄存器。
function PlcStations(props: {
    value: IntegrationForm["plc"];
    stations: readonly StationRun[] | null;
    problem?: string;
    onChange(stations: string[]): void;
}) {
    const { value, stations } = props;
    const known = (stations ?? []).map((s) => s.id);
    const ids = [...known, ...value.stations.filter((id) => !known.includes(id))];
    return (
        <fieldset className="link-headers" aria-label="由 PLC 触发的工位">
            <legend>由 PLC 触发的工位</legend>
            {ids.map((id) => {
                const index = value.stations.indexOf(id);
                const registers = index < 0 ? null : plcRegisters(value, index);
                const station = stations?.find((s) => s.id === id);
                return (
                    <div key={id} className="plc-station" data-testid={`plc-station-${id}`}>
                        <Switch
                            label={id}
                            checked={index >= 0}
                            onChange={(checked) =>
                                props.onChange(
                                    checked
                                        ? [...value.stations, id]
                                        : value.stations.filter((s) => s !== id),
                                )
                            }
                        />
                        {registers !== null && (
                            <span className="link-detail">
                                触发号 {registers.command}，状态 {registers.status[0]}~
                                {registers.status[1]}
                            </span>
                        )}
                        {index >= 0 && stations !== null && station === undefined && (
                            <p className="plc-warn">工位文件里没有这个工位</p>
                        )}
                        {index >= 0 && station?.trigger === "camera" && (
                            <p className="plc-warn">
                                这个工位不是等信号拍照的，PLC 给信号也不拍。到“流程”页改“拍照方式”。
                            </p>
                        )}
                    </div>
                );
            })}
            {stations?.length === 0 && <p className="link-note">工位文件里没有工位。</p>}
            {props.problem !== undefined && (
                <p className="link-note integration-error">{props.problem}</p>
            )}
        </fieldset>
    );
}

function PlcFields(props: {
    value: IntegrationForm["plc"];
    stations: readonly StationRun[] | null;
    problems: FormProblems;
    onChange(value: IntegrationForm["plc"]): void;
}) {
    const { value, problems } = props;
    const set = (changes: Partial<IntegrationForm["plc"]>) =>
        props.onChange({ ...value, ...changes });
    const [more, setMore] = useState(false);
    const moreWrong = [problems.unitId, problems.pollMs, problems.plcTimeoutMs].some(
        (p) => p !== undefined,
    );
    return (
        <>
            <Switch
                label="从 PLC 收拍照信号"
                checked={value.enabled}
                onChange={(enabled) => set({ enabled })}
            />
            <TextField
                label="PLC 的 IP"
                value={value.host}
                problem={problems.plcHost}
                placeholder="192.168.1.10"
                note="PLC 要打开 Modbus TCP 服务器"
                onChange={(host) => set({ host })}
            />
            <TextField
                label="端口"
                value={value.port}
                problem={problems.plcPort}
                onChange={(port) => set({ port })}
            />
            <TextField
                label="触发号起始寄存器"
                value={value.commandAddress}
                problem={problems.commandAddress}
                note="PLC 写，一个工位一个。从 0 数：手册里的 40101 填 100"
                onChange={(commandAddress) => set({ commandAddress })}
            />
            <TextField
                label="状态起始寄存器"
                value={value.statusAddress}
                problem={problems.statusAddress}
                note="软件写。第一个是心跳，后面一个工位四个：能不能触发、拍完的号、结果、做完的号"
                onChange={(statusAddress) => set({ statusAddress })}
            />
            <PlcStations
                value={value}
                stations={props.stations}
                problem={problems.plcStations}
                onChange={(stations) => set({ stations })}
            />
            <details
                className="param-more"
                open={more || moreWrong}
                onToggle={(e) => {
                    // 里面有填错的就一直展开着。
                    if (moreWrong) e.currentTarget.open = true;
                    else setMore(e.currentTarget.open);
                }}
            >
                <summary>更多</summary>
                <div className="plc-more">
                    <TextField
                        label="单元标识"
                        value={value.unitId}
                        problem={problems.unitId}
                        note="大部分 PLC 不检查；经过网关转 RTU 时填从站号"
                        onChange={(unitId) => set({ unitId })}
                    />
                    <TextField
                        label="多久读一次（毫秒）"
                        value={value.pollMs}
                        problem={problems.pollMs}
                        onChange={(pollMs) => set({ pollMs })}
                    />
                    <TextField
                        label="一次最多等多久（毫秒）"
                        value={value.timeoutMs}
                        problem={problems.plcTimeoutMs}
                        onChange={(timeoutMs) => set({ timeoutMs })}
                    />
                </div>
            </details>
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

export function IntegrationView(props: Props) {
    const { isAdmin, local, stations, authPaused, reloadKey, onDirtyChange } = props;
    const state = useIntegration(reloadKey, true);
    const { state: https, show: showHttps } = useHttps(reloadKey, HTTPS_POLL_MS);
    const tls = https?.supported ?? true; // 还没读到时先当成带，服务会再查
    const [httpsDirty, setHttpsDirty] = useState(false);
    const [dialog, setDialog] = useState<"mes" | "opcua" | null>(null);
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
        checked === "all"
            ? formProblems(form, tls)
            : checked === "mes"
              ? testProblems(form, tls)
              : {};
    const wrong = Object.keys(problems).length;

    const anyDirty = dirty || httpsDirty;
    useEffect(() => onDirtyChange(anyDirty), [anyDirty, onDirtyChange]);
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
        if (config === null || Object.keys(formProblems(form, tls)).length > 0) return;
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
        if (Object.keys(testProblems(form, tls)).length === 0) setAskTest(true);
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
                    {state?.config_error != null && "OPC UA、MES 和 PLC 触发都没打开。"}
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
                                tls={tls}
                                rejected={state?.opcua?.rejected_clients ?? 0}
                                certificates={saved.opcua.security !== "none"}
                                problems={problems}
                                onChange={(opcua) => change({ ...form, opcua })}
                                onTrust={() => setDialog("opcua")}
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
                                tls={tls}
                                problems={problems}
                                onChange={(mes) => change({ ...form, mes })}
                                onCertificate={() => setDialog("mes")}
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
                <section className="link-card" aria-label="PLC 触发拍照">
                    <h3>PLC 触发拍照（Modbus TCP）</h3>
                    {state !== null && <PlcStatus state={state} />}
                    {editable && (
                        <fieldset className="link-fields" disabled={locked}>
                            <PlcFields
                                value={form.plc}
                                stations={stations}
                                problems={problems}
                                onChange={(plc) => change({ ...form, plc })}
                            />
                        </fieldset>
                    )}
                </section>
                {https !== null && (
                    <WebEncryption
                        state={https}
                        isAdmin={isAdmin}
                        local={local}
                        locked={authPaused}
                        onState={showHttps}
                        onDirtyChange={setHttpsDirty}
                    />
                )}
            </div>
            {editable && (
                <p className="link-hint">
                    设置存在 {config.path}，每次保存前自动备份旧的。口令存进去以后不再显示。
                </p>
            )}
            {dialog === "mes" && (
                <MesCertificateDialog
                    url={form.mes.url.trim()}
                    current={form.mes.certificate}
                    onPick={(certificate) => {
                        change({ ...form, mes: { ...form.mes, certificate } });
                        setDialog(null);
                    }}
                    onCancel={() => setDialog(null)}
                />
            )}
            {dialog === "opcua" && <OpcUaTrustDialog onClose={() => setDialog(null)} />}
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
