// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { defineConfig, devices } from "@playwright/test";

// 两组测试：unit 不开浏览器，直接测 src 里的函数；e2e 起 build/dev 里编出的 oi_station（环境变量
// OI_BUILD_DIR 可以改），用浏览器打开 ui/dist。本机已经有 Chromium 时可以用 OI_CHROMIUM_PATH 指过去，
// 不用 npx playwright install。
const chromiumPath = process.env.OI_CHROMIUM_PATH;

export default defineConfig({
    outputDir: "test-results",
    reporter: "list",
    forbidOnly: process.env.CI !== undefined,
    use: {
        trace: "off",
        screenshot: "only-on-failure",
    },
    projects: [
        {
            name: "unit",
            testDir: "tests/unit",
        },
        {
            name: "e2e",
            testDir: "tests/e2e",
            timeout: 60_000,
            use: {
                ...devices["Desktop Chrome"],
                locale: "zh-CN",
                // 只连本机起的服务，不走系统设的代理。
                launchOptions: {
                    args: ["--no-proxy-server"],
                    // Linux 上没设 UTF-8 时，浏览器会把下载的中文文件名换成 download。
                    env: { LC_ALL: "C.UTF-8", ...process.env },
                    ...(chromiumPath === undefined ? {} : { executablePath: chromiumPath }),
                },
            },
        },
    ],
});
