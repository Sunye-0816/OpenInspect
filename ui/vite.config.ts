// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import react from "@vitejs/plugin-react";
import { defineConfig, type Plugin } from "vite";

// 编译出的 index.html 带内容安全策略：脚本、样式、连接（含 WebSocket）都只允许本站。
// 开发时不加：Vite 的热更新要用内联脚本。
const CONTENT_SECURITY_POLICY = [
    "default-src 'self'",
    "script-src 'self'",
    "style-src 'self'",
    "img-src 'self' data: blob:",
    "connect-src 'self'",
    "worker-src 'self'",
    "object-src 'none'",
    "base-uri 'none'",
    "form-action 'self'",
].join("; ");

function contentSecurityPolicy(): Plugin {
    return {
        name: "openinspect-content-security-policy",
        apply: "build",
        transformIndexHtml: () => [
            {
                tag: "meta",
                attrs: {
                    "http-equiv": "Content-Security-Policy",
                    content: CONTENT_SECURITY_POLICY,
                },
                injectTo: "head-prepend",
            },
        ],
    };
}

// npm run dev 时把 /api（含 WebSocket）转给本机的 oi_station，地址可以用环境变量改。
const service = process.env.OI_STATION_URL ?? "http://127.0.0.1:8640";

export default defineConfig({
    plugins: [react(), contentSecurityPolicy()],
    build: {
        // 打包进界面的第三方包（React、React Flow 等）的许可证和版权声明，随界面目录发布。
        // 用 .txt：oi_station 按纯文本给出，浏览器里打开 /licenses.txt 就能看。
        license: { fileName: "licenses.txt" },
    },
    server: {
        proxy: {
            "/api": { target: service, ws: true },
        },
    },
});
