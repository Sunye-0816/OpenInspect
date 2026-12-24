// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

// 让浏览器把内存里的文件存到“下载”文件夹。
export function saveBlob(blob: Blob, name: string): void {
    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");
    a.href = url;
    a.download = name;
    a.click();
    // 马上收回的话，有的浏览器还没开始存。
    setTimeout(() => URL.revokeObjectURL(url), 60_000);
}
