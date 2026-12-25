// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 证书文件的读写。证书有两种存法：文本的 PEM 和二进制的 DER，Windows 导出的 .cer、PLC 软件用的 .der 多是后一种；
// 接口只收 PEM。

import { saveBlob } from "./saveBlob";

const MAX_FILE_BYTES = 1024 * 1024;

export function base64Of(bytes: Uint8Array): string {
    let text = "";
    for (const byte of bytes) text += String.fromCharCode(byte);
    return btoa(text);
}

export function pemOf(der: Uint8Array): string {
    const lines = base64Of(der).match(/.{1,64}/g) ?? [];
    return `-----BEGIN CERTIFICATE-----\n${lines.join("\n")}\n-----END CERTIFICATE-----\n`;
}

// PEM 里第一张证书的 DER。
export function derOf(pem: string): Uint8Array<ArrayBuffer> {
    const body = /-----BEGIN CERTIFICATE-----([\s\S]*?)-----END CERTIFICATE-----/.exec(pem)?.[1];
    return Uint8Array.from(atob((body ?? "").replace(/\s/g, "")), (c) => c.charCodeAt(0));
}

// 同一张证书，不管换行写成什么样。
export function samePem(a: string, b: string): boolean {
    return a.replace(/\s/g, "") === b.replace(/\s/g, "");
}

export async function readBytes(file: File): Promise<Uint8Array> {
    if (file.size > MAX_FILE_BYTES) throw new Error("文件太大，不是证书");
    return new Uint8Array(await file.arrayBuffer());
}

// 读证书文件，两种存法都收，返回 PEM。
export async function readCertificateFile(file: File): Promise<string> {
    const bytes = await readBytes(file);
    const text = new TextDecoder().decode(bytes);
    if (text.includes("-----BEGIN CERTIFICATE-----")) return text;
    if (bytes[0] !== 0x30) throw new Error("这个文件不是证书");
    return pemOf(bytes);
}

export function savePem(pem: string, name: string): void {
    saveBlob(new Blob([pem], { type: "application/x-x509-ca-cert" }), name);
}

export function saveDer(pem: string, name: string): void {
    saveBlob(new Blob([derOf(pem)], { type: "application/x-x509-ca-cert" }), name);
}
