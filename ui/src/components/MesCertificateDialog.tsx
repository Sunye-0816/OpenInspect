// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 看 MES 用的是哪张证书（接口文档 3.16），核对过指纹以后只认它；也可以从文件选 MES 那边给的证书。选中的填进表单，
// 保存以后才生效。

import { useEffect, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { MesCertificate } from "../api/types";
import { readCertificateFile, samePem } from "../certificates";
import { CertificateFacts } from "./CertificateFacts";
import { ModalDialog } from "./ModalDialog";

interface Props {
    url: string;
    current: string; // 现在只认的证书，没有时为空字符串
    onPick(pem: string): void;
    onCancel(): void;
}

function errorText(e: unknown): string {
    if (!(e instanceof ApiError)) return e instanceof Error ? e.message : String(e);
    const detail = e.reason === "mes_unreachable" || e.status === 400 ? `（${e.message}）` : "";
    return describeError(e) + detail;
}

export function MesCertificateDialog({ url, current, onPick, onCancel }: Props) {
    const [found, setFound] = useState<MesCertificate | null>(null);
    const [error, setError] = useState<string | null>(null);
    const [fileError, setFileError] = useState<string | null>(null);

    useEffect(() => {
        let active = true;
        api.mesCertificate(url).then(
            (result) => {
                if (active) setFound(result);
            },
            (e: unknown) => {
                if (active) setError(errorText(e));
            },
        );
        return () => {
            active = false;
        };
    }, [url]);

    async function pickFile(file: File | undefined) {
        setFileError(null);
        if (file === undefined) return;
        try {
            onPick(await readCertificateFile(file));
        } catch (e) {
            setFileError(errorText(e));
        }
    }

    const same = found !== null && current !== "" && samePem(found.certificate.pem, current);
    return (
        <ModalDialog title="MES 的证书" className="certificate-dialog" onCancel={onCancel}>
            <div className="dialog-body">
                {error !== null ? (
                    <p className="error" role="alert">
                        看不到 MES 的证书：{error}
                    </p>
                ) : found === null ? (
                    <p>正在连 MES…</p>
                ) : (
                    <>
                        <CertificateFacts
                            certificate={found.certificate}
                            testId="mes-certificate"
                        />
                        <p data-testid="mes-trust">
                            {same
                                ? "就是现在只认的那一张。"
                                : found.trusted_by_system
                                  ? "这台电脑信任它，不用另外指定。"
                                  : `这台电脑不信任它：${found.problem ?? ""}。给 MES 工程师看指纹，和他们那边的一样，再点“只认这张证书”。`}
                        </p>
                    </>
                )}
                <label>
                    也可以选 MES 那边给的证书文件（它自己的，或者证书机构的）
                    <input
                        type="file"
                        accept=".crt,.cer,.pem,.der"
                        onChange={(e) => void pickFile(e.target.files?.[0])}
                    />
                </label>
                {fileError !== null && (
                    <p className="error" role="alert">
                        {fileError}
                    </p>
                )}
                <div className="actions">
                    <button type="button" onClick={onCancel}>
                        关闭
                    </button>
                    {found !== null && !same && (
                        <button
                            type="button"
                            className={found.trusted_by_system ? "" : "primary"}
                            onClick={() => onPick(found.certificate.pem)}
                        >
                            只认这张证书
                        </button>
                    )}
                </div>
            </div>
        </ModalDialog>
    );
}
