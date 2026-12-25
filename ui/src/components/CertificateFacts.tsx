// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一张证书给人看的内容：是谁的、写着哪些名字、到什么时候、指纹。指纹整串写出来，核对时要一个一个比。

import type { CertificateInfo } from "../api/types";
import { timeText } from "../text";

interface Props {
    certificate: CertificateInfo;
    testId?: string;
}

export function CertificateFacts({ certificate, testId }: Props) {
    const { subject, issuer, self_signed, names, not_before, not_after, sha256 } = certificate;
    const day = (time: string) => timeText(time).slice(0, 10);
    return (
        <dl className="certificate" data-testid={testId}>
            <dt>名称</dt>
            <dd>{subject === "" ? "（没写）" : subject}</dd>
            {names.length > 0 && (
                <>
                    <dt>用在</dt>
                    <dd>{names.join("、")}</dd>
                </>
            )}
            <dt>签发者</dt>
            <dd>{self_signed ? "自己（自签名）" : issuer}</dd>
            <dt>有效期</dt>
            <dd>
                {day(not_before)} 到 {day(not_after)}
            </dd>
            <dt>SHA-256 指纹</dt>
            <dd className="fingerprint">{sha256}</dd>
        </dl>
    );
}
