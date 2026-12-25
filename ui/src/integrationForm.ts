// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “对接”页的表单和 integration.json 的内容（接口文档 3.16，写法见 docs/io-opcua.md、docs/io-mes-http.md、
// docs/io-plc-trigger.md）互相换。检查和服务的一样，先在界面上挑出来，好写在填错的那一格旁边；服务照样会再查一遍。

export type ListenMode = "local" | "all" | "address";
export type Anonymous = "none" | "read" | "write";
export type Security = "none" | "optional" | "required";
export type EqualsType = "number" | "string" | "true" | "false" | "null";

export interface HeaderField {
    name: string;
    value: string;
    // 服务上存着这个名字的值，读不出来。没填新的、名字也没改时沿用；新加的为 null。
    saved: string | null;
}

// 数字的格子也存成文字：填到一半时不是数字。
export interface IntegrationForm {
    device: string;
    opcua: {
        enabled: boolean;
        listen: ListenMode;
        address: string; // listen 为 address 时的 IP
        port: string;
        anonymous: Anonymous;
        maxMeasurements: string;
        security: Security;
        trustAnyClient: boolean; // 加密的客户端什么证书都收
    };
    mes: {
        enabled: boolean;
        url: string;
        certificate: string; // 只认这一张（PEM）；空的按系统信任的证书机构检查
        headers: HeaderField[];
        timeoutMs: string;
        checkBody: boolean; // 收没收下写在应答的正文里
        pointer: string;
        equalsType: EqualsType;
        equals: string; // equalsType 为 number、string 时的值
    };
    // 从 PLC 收拍照信号（Modbus TCP）。
    plc: {
        enabled: boolean;
        host: string;
        port: string;
        unitId: string;
        commandAddress: string;
        statusAddress: string;
        stations: string[]; // 顺序就是寄存器的顺序
        pollMs: string;
        timeoutMs: string;
    };
}

// 填错的格子和说明。请求头的键是 headers.<第几个>.name、headers.<第几个>.value。
export type FormProblems = Readonly<Record<string, string>>;

const LOCAL = "127.0.0.1";
const ALL = "0.0.0.0";

export const EMPTY_FORM: IntegrationForm = {
    device: "",
    opcua: {
        enabled: false,
        listen: "local",
        address: "",
        port: "4840",
        anonymous: "read",
        maxMeasurements: "32",
        security: "none",
        trustAnyClient: false,
    },
    mes: {
        enabled: false,
        url: "",
        certificate: "",
        headers: [],
        timeoutMs: "5000",
        checkBody: false,
        pointer: "",
        equalsType: "number",
        equals: "",
    },
    plc: {
        enabled: false,
        host: "",
        port: "502",
        unitId: "1",
        commandAddress: "100",
        statusAddress: "200",
        stations: [],
        pollMs: "20",
        timeoutMs: "1000",
    },
};

type Fields = Record<string, unknown>;

function fieldsOf(v: unknown): Fields | null {
    return typeof v === "object" && v !== null && !Array.isArray(v) ? (v as Fields) : null;
}

function text(v: unknown, fallback: string): string {
    return typeof v === "string" ? v : typeof v === "number" ? String(v) : fallback;
}

function opcuaForm(section: Fields): IntegrationForm["opcua"] {
    const defaults = EMPTY_FORM.opcua;
    const listen = text(section.listen, LOCAL);
    const { anonymous, security } = section;
    return {
        enabled: section.enabled !== false,
        listen: listen === LOCAL ? "local" : listen === ALL ? "all" : "address",
        address: listen === LOCAL || listen === ALL ? "" : listen,
        port: text(section.port, defaults.port),
        anonymous: anonymous === "none" || anonymous === "write" ? anonymous : "read",
        maxMeasurements: text(section.max_measurements, defaults.maxMeasurements),
        security: security === "optional" || security === "required" ? security : "none",
        trustAnyClient: section.trust_any_client === true,
    };
}

function equalsForm(value: unknown): Pick<IntegrationForm["mes"], "equalsType" | "equals"> {
    if (typeof value === "string") return { equalsType: "string", equals: value };
    if (typeof value === "number") return { equalsType: "number", equals: String(value) };
    if (value === true) return { equalsType: "true", equals: "" };
    if (value === false) return { equalsType: "false", equals: "" };
    return { equalsType: "null", equals: "" };
}

function mesForm(section: Fields): IntegrationForm["mes"] {
    const defaults = EMPTY_FORM.mes;
    const success = fieldsOf(section.success);
    return {
        enabled: section.enabled !== false,
        url: text(section.url, ""),
        certificate: text(section.certificate, ""),
        headers: Object.keys(fieldsOf(section.headers) ?? {}).map((name) => ({
            name,
            value: "",
            saved: name,
        })),
        timeoutMs: text(section.timeout_ms, defaults.timeoutMs),
        checkBody: success !== null,
        pointer: success === null ? "" : text(success.pointer, ""),
        ...(success === null
            ? { equalsType: defaults.equalsType, equals: defaults.equals }
            : equalsForm(success.equals)),
    };
}

function plcForm(section: Fields): IntegrationForm["plc"] {
    const defaults = EMPTY_FORM.plc;
    const stations: unknown[] = Array.isArray(section.stations) ? section.stations : [];
    return {
        enabled: section.enabled !== false,
        host: text(section.host, ""),
        port: text(section.port, defaults.port),
        unitId: text(section.unit_id, defaults.unitId),
        commandAddress: text(section.command_address, ""),
        statusAddress: text(section.status_address, ""),
        stations: stations.filter((s): s is string => typeof s === "string"),
        pollMs: text(section.poll_ms, defaults.pollMs),
        timeoutMs: text(section.timeout_ms, defaults.timeoutMs),
    };
}

// content 是接口给的、检查通过的内容；还没有文件时为 null。
export function formOf(content: unknown): IntegrationForm {
    const root = fieldsOf(content);
    if (root === null) return EMPTY_FORM;
    const opcua = fieldsOf(root.opcua);
    const mes = fieldsOf(root.mes);
    const plc = fieldsOf(root.plc);
    return {
        device: text(root.device, ""),
        opcua: opcua === null ? EMPTY_FORM.opcua : opcuaForm(opcua),
        mes: mes === null ? EMPTY_FORM.mes : mesForm(mes),
        plc: plc === null ? EMPTY_FORM.plc : plcForm(plc),
    };
}

export function sameForm(a: IntegrationForm, b: IntegrationForm): boolean {
    return JSON.stringify(a) === JSON.stringify(b);
}

// MES 没打开、什么也没填时，文件里不写 mes。
function mesLeftOut({ mes }: IntegrationForm): boolean {
    return !mes.enabled && mes.url.trim() === "" && mes.headers.length === 0;
}

// PLC 同样。
function plcLeftOut({ plc }: IntegrationForm): boolean {
    return !plc.enabled && plc.host.trim() === "" && plc.stations.length === 0;
}

function plcSection(plc: IntegrationForm["plc"]): Fields {
    return {
        enabled: plc.enabled,
        host: plc.host.trim(),
        port: Number(plc.port),
        unit_id: Number(plc.unitId),
        command_address: Number(plc.commandAddress),
        status_address: Number(plc.statusAddress),
        stations: plc.stations,
        poll_ms: Number(plc.pollMs),
        timeout_ms: Number(plc.timeoutMs),
    };
}

// 表单换成 integration.json 的内容，要先检查过。没改的请求头写 null，服务沿用存着的值。
export function contentOf(form: IntegrationForm): Fields {
    const { opcua, mes } = form;
    const server: Fields = {
        enabled: opcua.enabled,
        listen:
            opcua.listen === "local" ? LOCAL : opcua.listen === "all" ? ALL : opcua.address.trim(),
        port: Number(opcua.port),
        anonymous: opcua.anonymous,
        max_measurements: Number(opcua.maxMeasurements),
    };
    // 不加密时不写：不带加密的版本不认这几项，旧版本也还能读这份文件。
    if (opcua.security !== "none") {
        server.security = opcua.security;
        if (opcua.trustAnyClient) server.trust_any_client = true;
    }
    const content: Fields = {
        format: "openinspect.integration",
        version: 1,
        device: form.device.trim(),
        opcua: server,
    };
    if (!plcLeftOut(form)) content.plc = plcSection(form.plc);
    if (mesLeftOut(form)) return content;
    const section: Fields = { enabled: mes.enabled, url: mes.url.trim() };
    if (mes.certificate !== "" && usesTls(mes.url)) section.certificate = mes.certificate;
    if (mes.headers.length > 0) {
        section.headers = Object.fromEntries(
            mes.headers.map((h) => [h.name.trim(), keepsSaved(h) ? null : h.value.trim()]),
        );
    }
    section.timeout_ms = Number(mes.timeoutMs);
    if (mes.checkBody) section.success = { pointer: mes.pointer.trim(), equals: equalsOf(mes) };
    content.mes = section;
    return content;
}

function equalsOf({ equalsType, equals }: IntegrationForm["mes"]): unknown {
    switch (equalsType) {
        case "string":
            return equals;
        case "number":
            return Number(equals);
        case "true":
            return true;
        case "false":
            return false;
        case "null":
            return null;
    }
}

// 这个请求头沿用服务上存着的值。
export function keepsSaved(header: HeaderField): boolean {
    return header.saved !== null && header.saved === header.name.trim() && header.value === "";
}

function integerProblem(value: string, min: number, max: number): string | null {
    const ok = /^\d{1,9}$/.test(value.trim()) && Number(value) >= min && Number(value) <= max;
    return ok ? null : `填 ${min} 到 ${max} 的整数`;
}

function deviceProblem(device: string): string | null {
    const name = device.trim();
    if (name === "") return "填这台设备的名字，例如 AOI-01";
    if (/\p{Cc}/u.test(name)) return "不能有控制字符";
    return new TextEncoder().encode(name).length > 128 ? "太长了，最多 128 字节" : null;
}

export function usesTls(url: string): boolean {
    return url.trim().startsWith("https://");
}

// tls：这个版本带不带加密。
function urlProblem(value: string, tls: boolean): string | null {
    const url = value.trim();
    if (url === "") return "填 MES 的地址";
    if (!tls && /^https:/i.test(url)) return "这个版本不带加密，只能用 http://";
    const scheme = /^https?:\/\//.exec(url)?.[0];
    if (scheme === undefined) return `要以 http://${tls ? " 或者 https://" : ""} 开头`;
    if (!/^[!-~]*$/.test(url) || url.includes("#")) {
        return "不能有中文、空格和 #，要写成 % 编码";
    }
    const authority = url.slice(scheme.length).split(/[/?]/, 1)[0] ?? "";
    if (authority.includes("@")) return "用户名和密码不要写在地址里，用请求头 Authorization";
    const match = /^(?:\[[\w:.%]+\]|[\w.-]+)(?::(\d{1,5}))?$/.exec(authority);
    const port = match?.[1] === undefined ? 1 : Number(match[1]);
    if (match === null || port < 1 || port > 65535) {
        return `写成 ${scheme}主机:端口/路径，例如 ${scheme}192.168.1.50:8080/api`;
    }
    return null;
}

// 发送的代码自己写的请求头。
const RESERVED_HEADERS = ["host", "content-length", "transfer-encoding", "connection"];

function headerProblems(headers: readonly HeaderField[]): Record<string, string> {
    const problems: Record<string, string> = {};
    const seen = new Set<string>();
    headers.forEach((header, i) => {
        const name = header.name.trim();
        const lower = name.toLowerCase();
        if (name === "") problems[`headers.${i}.name`] = "填名字，不要的删掉";
        else if (!/^[\w-]+$/.test(name)) {
            problems[`headers.${i}.name`] = "只能用字母、数字、- 和 _";
        } else if (RESERVED_HEADERS.includes(lower)) {
            problems[`headers.${i}.name`] = "这个由服务自己写，不用填";
        } else if (seen.has(lower)) problems[`headers.${i}.name`] = "和前面的重名";
        seen.add(lower);
        if (keepsSaved(header)) return;
        const value = header.value.trim();
        if (value === "") {
            problems[`headers.${i}.value`] =
                header.saved === null ? "填上值" : "改了名字，值要重新填";
        } else if (/\p{Cc}/u.test(value)) problems[`headers.${i}.value`] = "不能有控制字符";
    });
    return problems;
}

function mesProblems(mes: IntegrationForm["mes"], tls: boolean): Record<string, string | null> {
    const problems: Record<string, string | null> = {
        url: urlProblem(mes.url, tls),
        ...headerProblems(mes.headers),
        timeoutMs: integerProblem(mes.timeoutMs, 100, 60000),
    };
    if (!mes.checkBody) return problems;
    // JSON Pointer：每一段前面有 /，~ 只能是 ~0、~1。
    if (!/^(?:\/(?:[^~/]|~[01])*)+$/.test(mes.pointer.trim())) {
        problems.pointer = "写成 /code 或 /result/code 这样";
    }
    if (
        mes.equalsType === "number" &&
        (mes.equals.trim() === "" || !Number.isFinite(Number(mes.equals)))
    ) {
        problems.equals = "填一个数字";
    }
    return problems;
}

export interface Registers {
    command: number;
    status: [number, number]; // 第一个、最后一个
}

// 第 index 个工位的寄存器（docs/io-plc-trigger.md）；起始寄存器没填对时为 null。
export function plcRegisters(plc: IntegrationForm["plc"], index: number): Registers | null {
    if (addressProblem(plc.commandAddress) !== null) return null;
    if (addressProblem(plc.statusAddress) !== null) return null;
    const first = Number(plc.statusAddress) + 1 + 4 * index;
    return { command: Number(plc.commandAddress) + index, status: [first, first + 3] };
}

const MAX_PLC_STATIONS = 30;

function addressProblem(value: string): string | null {
    return integerProblem(value, 0, 65535);
}

function plcProblems(plc: IntegrationForm["plc"]): Record<string, string | null> {
    const count = plc.stations.length;
    const problems: Record<string, string | null> = {
        plcHost: /^[\w.:%-]+$/.test(plc.host.trim()) ? null : "填 PLC 的 IP，例如 192.168.1.10",
        plcPort: integerProblem(plc.port, 1, 65535),
        unitId: integerProblem(plc.unitId, 0, 255),
        commandAddress: addressProblem(plc.commandAddress),
        statusAddress: addressProblem(plc.statusAddress),
        plcStations:
            count === 0
                ? "至少勾一个工位"
                : count > MAX_PLC_STATIONS
                  ? `最多 ${MAX_PLC_STATIONS} 个工位`
                  : null,
        pollMs: integerProblem(plc.pollMs, 5, 1000),
        plcTimeoutMs: integerProblem(plc.timeoutMs, 100, 10000),
    };
    if (problems.commandAddress !== null || problems.statusAddress !== null) return problems;
    // 两块寄存器都不能超出 65535，也不能重叠。
    const command = Number(plc.commandAddress);
    const status = Number(plc.statusAddress);
    const commandEnd = command + count;
    const statusEnd = status + 1 + 4 * count;
    if (commandEnd > 65536) problems.commandAddress = "太大了，后面的工位放不下";
    if (statusEnd > 65536) problems.statusAddress = "太大了，后面的工位放不下";
    if (command < statusEnd && status < commandEnd) {
        problems.statusAddress = `和触发号重叠了：状态要占 ${1 + 4 * count} 个，触发号占 ${count} 个`;
    }
    return problems;
}

function dropEmpty(problems: Record<string, string | null>): FormProblems {
    return Object.fromEntries(
        Object.entries(problems).filter((entry): entry is [string, string] => entry[1] !== null),
    );
}

// 保存前的检查。关掉的一样也要填对（服务也这么查），什么都没填的 MES、PLC 除外。tls：这个版本带不带加密。
export function formProblems(form: IntegrationForm, tls = true): FormProblems {
    const { opcua } = form;
    return dropEmpty({
        device: deviceProblem(form.device),
        address:
            opcua.listen !== "address" || /^[A-Za-z0-9.:-]+$/.test(opcua.address.trim())
                ? null
                : "填这台电脑接 PLC 那个网口的 IP，例如 192.168.1.10",
        port: integerProblem(opcua.port, 1, 65535),
        maxMeasurements: integerProblem(opcua.maxMeasurements, 1, 1000),
        security: tls || opcua.security === "none" ? null : "这个版本不带加密",
        ...(mesLeftOut(form) ? {} : mesProblems(form.mes, tls)),
        ...(plcLeftOut(form) ? {} : plcProblems(form.plc)),
    });
}

// 发测试消息只用设备名和 MES 那一半，别的没填好也能试。
export function testProblems(form: IntegrationForm, tls = true): FormProblems {
    return dropEmpty({ device: deviceProblem(form.device), ...mesProblems(form.mes, tls) });
}

export function testContentOf(form: IntegrationForm): Fields {
    const content = contentOf(form);
    delete content.opcua;
    delete content.plc;
    return content;
}
