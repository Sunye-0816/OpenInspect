// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// OPC UA 加密的证书（接口文档 3.16）：服务器自己的证书，信任哪些客户端。都是点了马上生效，不用再保存。
// 客户端第一次来连会被拒绝，出现在名单里；开着这个对话框时一直在读，PLC 一来连就看得到。

import { useCallback, useEffect, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { OpcUaCertificate, OpcUaClient, OpcUaClients } from "../api/types";
import { readCertificateFile, saveDer } from "../certificates";
import { timeText } from "../text";
import { CertificateFacts } from "./CertificateFacts";
import { ConfirmDialog } from "./ConfirmDialog";
import { ModalDialog } from "./ModalDialog";

const POLL_MS = 2000;

type Question = { kind: "renew" } | { kind: "distrust"; client: OpcUaClient };

function errorText(e: unknown): string {
    if (e instanceof ApiError) {
        return e.status === 409
            ? "信任的客户端满了（最多 200 个），先删掉不用的"
            : describeError(e);
    }
    return e instanceof Error ? e.message : String(e);
}

function ClientRow(props: {
    client: OpcUaClient;
    timeLabel: string;
    action: string;
    busy: boolean;
    onAction(): void;
}) {
    const { client, timeLabel, action, busy, onAction } = props;
    const { subject, sha256 } = client.certificate;
    return (
        <li data-testid={`client-${sha256}`}>
            <div>
                <p className="client-name">{subject === "" ? "（没写名称）" : subject}</p>
                <p className="link-detail">
                    {client.application_uri} · {timeLabel} {timeText(client.time)}
                </p>
                <p className="link-detail fingerprint">{sha256}</p>
            </div>
            <button type="button" disabled={busy} onClick={onAction}>
                {action}
            </button>
        </li>
    );
}

export function OpcUaTrustDialog({ onClose }: { onClose(): void }) {
    const [certificate, setCertificate] = useState<OpcUaCertificate | null>(null);
    const [clients, setClients] = useState<OpcUaClients | null>(null);
    const [question, setQuestion] = useState<Question | null>(null);
    const [busy, setBusy] = useState(false);
    const [error, setError] = useState<string | null>(null);
    const version = useRef(0); // 改过名单以后，之前发出去的读不要

    const read = useCallback(async () => {
        const started = version.current;
        const next = await api.opcUaClients();
        if (started === version.current) setClients(next);
    }, []);

    useEffect(() => {
        let active = true;
        let timer: ReturnType<typeof setTimeout> | undefined;
        const fail = (e: unknown) => {
            if (active) setError(errorText(e));
        };
        async function poll() {
            await read().catch(fail);
            if (active) timer = setTimeout(() => void poll(), POLL_MS);
        }
        void poll();
        api.opcUaCertificate().then((next) => {
            if (active) setCertificate(next);
        }, fail);
        const counter = version;
        return () => {
            active = false;
            counter.current++;
            clearTimeout(timer);
        };
    }, [read]);

    // 做一件事，做完马上重新读名单。
    async function act(what: string, action: () => Promise<unknown>) {
        setQuestion(null);
        setBusy(true);
        setError(null);
        try {
            await action();
            version.current++;
            await read();
        } catch (e) {
            setError(`${what}：${errorText(e)}`);
        } finally {
            setBusy(false);
        }
    }

    const trust = (client: OpcUaClient) =>
        act("没信任成", () => api.trustOpcUaClient({ sha256: client.certificate.sha256 }));

    return (
        <ModalDialog
            title="OPC UA 的证书和客户端"
            className="certificate-dialog"
            onCancel={onClose}
        >
            <div className="dialog-body">
                {error !== null && (
                    <p className="error" role="alert">
                        {error}
                    </p>
                )}
                <section aria-label="想连的客户端">
                    <h3>来连过、还没信任的</h3>
                    {clients !== null && clients.rejected.length === 0 ? (
                        <p className="link-note">
                            没有。让 PLC 连一次，它就会出现在这里，核对指纹以后点“信任”。
                        </p>
                    ) : (
                        <ul className="opcua-clients">
                            {clients?.rejected.map((client) => (
                                <ClientRow
                                    key={client.certificate.sha256}
                                    client={client}
                                    timeLabel="最近来连"
                                    action="信任"
                                    busy={busy}
                                    onAction={() => void trust(client)}
                                />
                            ))}
                        </ul>
                    )}
                    <label>
                        也可以先导入客户端的证书文件
                        <input
                            type="file"
                            accept=".der,.crt,.cer,.pem"
                            disabled={busy}
                            onChange={(e) => {
                                const file = e.target.files?.[0];
                                e.target.value = "";
                                if (file === undefined) return;
                                void act("没导入成", async () =>
                                    api.trustOpcUaClient({
                                        certificate: await readCertificateFile(file),
                                    }),
                                );
                            }}
                        />
                    </label>
                </section>
                <section aria-label="信任的客户端">
                    <h3>信任的</h3>
                    {clients !== null && clients.trusted.length === 0 ? (
                        <p className="link-note">还没有。</p>
                    ) : (
                        <ul className="opcua-clients">
                            {clients?.trusted.map((client) => (
                                <ClientRow
                                    key={client.certificate.sha256}
                                    client={client}
                                    timeLabel="信任于"
                                    action="不再信任"
                                    busy={busy}
                                    onAction={() => setQuestion({ kind: "distrust", client })}
                                />
                            ))}
                        </ul>
                    )}
                </section>
                {certificate !== null && (
                    <section aria-label="服务器的证书">
                        <h3>这台设备的证书</h3>
                        <p className="link-note">PLC 那边也要信任它：下载以后导进 PLC。</p>
                        <CertificateFacts certificate={certificate} testId="opcua-certificate" />
                        <p className="link-detail">应用程序 URI：{certificate.application_uri}</p>
                        <div className="link-test">
                            <button
                                type="button"
                                onClick={() => saveDer(certificate.pem, "OpenInspect-OPCUA.der")}
                            >
                                下载证书
                            </button>
                            <button
                                type="button"
                                disabled={busy}
                                onClick={() => setQuestion({ kind: "renew" })}
                            >
                                重新生成…
                            </button>
                        </div>
                    </section>
                )}
                <div className="actions">
                    <button type="button" className="primary" onClick={onClose}>
                        关闭
                    </button>
                </div>
            </div>
            {question?.kind === "renew" && (
                <ConfirmDialog
                    title="重新生成证书"
                    message="OPC UA 服务器会重启，连着的客户端会断开。用加密连接的客户端要重新信任这台设备的新证书才能再连上。"
                    confirmText="重新生成"
                    onConfirm={() =>
                        void act("没生成成", async () =>
                            setCertificate(await api.renewOpcUaCertificate()),
                        )
                    }
                    onCancel={() => setQuestion(null)}
                />
            )}
            {question?.kind === "distrust" && (
                <ConfirmDialog
                    title="不再信任这个客户端"
                    message={`${question.client.certificate.subject} 会马上断开，不能再用加密连接。OPC UA 服务器会重启，别的客户端也会断一下，自己重新连上。`}
                    confirmText="不再信任"
                    onConfirm={() =>
                        void act("没取消成", () =>
                            api.distrustOpcUaClient(question.client.certificate.sha256),
                        )
                    }
                    onCancel={() => setQuestion(null)}
                />
            )}
        </ModalDialog>
    );
}
