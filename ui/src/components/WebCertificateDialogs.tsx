// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 换网页的证书：软件自己生成一张，或者导入工厂发的。换上以后新打开的页面马上用新证书，原来的不留。

import { type FormEvent, type ReactNode, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { HttpsCertificateRequest, HttpsState } from "../api/types";
import { base64Of, readBytes, readCertificateFile } from "../certificates";
import { ModalDialog } from "./ModalDialog";

interface DialogProps {
    onDone(state: HttpsState): void;
    onCancel(): void;
}

function errorText(e: unknown): string {
    if (!(e instanceof ApiError)) return e instanceof Error ? e.message : String(e);
    // 账号那边的 bad_password 是另一个意思。
    return e.reason === "bad_password" ? "密码不对，或者这个文件要密码" : describeError(e);
}

function CertificateForm(
    props: DialogProps & {
        title: string;
        submitText: string;
        disabled: boolean;
        // 填的东西换成请求；读不了文件时抛 Error，message 是给人看的原因。
        request(): Promise<HttpsCertificateRequest> | HttpsCertificateRequest;
        children: ReactNode;
    },
) {
    const { title, submitText, disabled, request, onDone, onCancel, children } = props;
    const [busy, setBusy] = useState(false);
    const [error, setError] = useState<string | null>(null);

    async function submit(event: FormEvent) {
        event.preventDefault();
        setBusy(true);
        setError(null);
        try {
            onDone(await api.setHttpsCertificate(await request()));
        } catch (e) {
            setError(errorText(e));
            setBusy(false);
        }
    }

    return (
        <ModalDialog title={title} onCancel={busy ? () => {} : onCancel}>
            <form onSubmit={(e) => void submit(e)}>
                {children}
                {location.protocol === "https:" && (
                    <p className="link-note">
                        这个页面就是从加密的地址打开的，换了以后可能会断开。刷新页面，浏览器再提示“不安全”时继续就行。
                    </p>
                )}
                {error !== null && (
                    <p className="error" role="alert">
                        {error}
                    </p>
                )}
                <div className="actions">
                    <button type="button" disabled={busy} onClick={onCancel}>
                        取消
                    </button>
                    <button type="submit" className="primary" disabled={busy || disabled}>
                        {busy ? "正在换…" : submitText}
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}

export function GenerateCertificateDialog({
    names,
    ...rest
}: DialogProps & { names: readonly string[] }) {
    const [text, setText] = useState(names.join("\n"));
    const list = text
        .split(/[\s,，、;；]+/)
        .map((name) => name.trim())
        .filter((name) => name !== "");
    return (
        <CertificateForm
            {...rest}
            title="生成网页的证书"
            submitText="生成"
            disabled={list.length === 0 || list.length > 50}
            request={() => ({ generate: { names: list } })}
        >
            <p>
                浏览器地址栏里用到的名字和 IP
                都要写在证书上，不然会报名字不对。下面是这台电脑现在的名字和地址，可以加减。
            </p>
            <label>
                名字和 IP，一行一个
                <textarea
                    rows={5}
                    spellCheck={false}
                    value={text}
                    onChange={(e) => setText(e.target.value)}
                />
            </label>
            <p className="link-note">有效期 10 年。别的电脑上装过旧证书的，要换成新的再装一次。</p>
        </CertificateForm>
    );
}

type ImportKind = "pkcs12" | "pem";

export function ImportCertificateDialog(props: DialogProps) {
    const [kind, setKind] = useState<ImportKind>("pkcs12");
    const [bundle, setBundle] = useState<File | null>(null);
    const [certificate, setCertificate] = useState<File | null>(null);
    const [key, setKey] = useState<File | null>(null);
    const [password, setPassword] = useState("");
    const ready = kind === "pkcs12" ? bundle !== null : certificate !== null && key !== null;

    async function request(): Promise<HttpsCertificateRequest> {
        if (kind === "pkcs12") {
            const bytes = await readBytes(bundle!);
            return { import: { pkcs12: base64Of(bytes), password } };
        }
        const pem = await readCertificateFile(certificate!);
        const privateKey = new TextDecoder().decode(await readBytes(key!));
        if (!privateKey.includes("-----BEGIN ")) {
            throw new Error("私钥文件看不懂：要文本的 PEM 格式");
        }
        return { import: { certificate: pem, private_key: privateKey, password } };
    }

    const file = (label: string, accept: string, set: (file: File | null) => void) => (
        <label key={label}>
            {label}
            <input type="file" accept={accept} onChange={(e) => set(e.target.files?.[0] ?? null)} />
        </label>
    );
    const option = (value: ImportKind, label: string) => (
        <label>
            <input
                type="radio"
                name="import-kind"
                checked={kind === value}
                onChange={() => setKind(value)}
            />
            {label}
        </label>
    );
    return (
        <CertificateForm
            {...props}
            title="导入网页的证书"
            submitText="导入"
            disabled={!ready}
            request={request}
        >
            <p>工厂的 IT 部门发的证书在这里导入。中间证书放在同一个文件里，跟在服务器证书后面。</p>
            <fieldset className="import-kind">
                {option("pkcs12", "一个 .pfx 或 .p12 文件")}
                {option("pem", "证书和私钥两个文件")}
            </fieldset>
            {kind === "pkcs12"
                ? file("证书文件", ".pfx,.p12", setBundle)
                : [
                      file("证书", ".crt,.cer,.pem,.der", setCertificate),
                      file("私钥", ".key,.pem", setKey),
                  ]}
            <label>
                密码（没有就空着）
                <input
                    type="password"
                    autoComplete="off"
                    value={password}
                    onChange={(e) => setPassword(e.target.value)}
                />
            </label>
        </CertificateForm>
    );
}
