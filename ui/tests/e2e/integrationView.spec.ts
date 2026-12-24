// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “对接”页（接口文档 3.16）：谁能改、填错和别人先改了怎么说、没保存就离开先问、口令只进不出、测试消息；
// 最后一个用真的 oi_station：运行中打开、关掉、再打开 MES，一件不丢。

import { createServer } from "node:http";
import type { AddressInfo } from "node:net";
import { readFileSync } from "node:fs";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import type { IntegrationState, Role } from "../../src/api/types";
import { FakeStation } from "./fakeStation";
import { login, watchPolicyViolations } from "./pages";
import { ADMIN, GRAY_STATION, TestStation } from "./station";

const SAVED = {
    format: "openinspect.integration",
    version: 1,
    device: "AOI-01",
    opcua: {
        enabled: true,
        listen: "0.0.0.0",
        port: 4840,
        anonymous: "read",
        max_measurements: 32,
    },
    mes: {
        enabled: true,
        url: "http://192.168.1.50:8080/api/inspection",
        headers: { Authorization: "Bearer h-secret" },
        timeout_ms: 5000,
    },
};

const PLC_STATE: NonNullable<IntegrationState["plc"]> = {
    address: "192.168.1.20:502",
    connected: true,
    error: null,
    stations: [
        {
            station: "top",
            number: 1287,
            captured: 1287,
            done: 1286,
            result: 1,
            time: "2026-12-11T09:21:30.120+08:00",
        },
        {
            station: "side",
            number: 1286,
            captured: 1285,
            done: 1286,
            result: 5,
            time: "2026-12-11T09:21:29.480+08:00",
        },
        { station: "old", number: null, captured: 0, done: 0, result: 0, time: null },
    ],
};

async function open(page: Page, fake: FakeStation, role: Role) {
    fake.tokens.set("tok", { user: "li", role });
    fake.users.set("li", { password: "li-pass", role });
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok"));
    await page.goto(fake.url());
    const { socket } = await fake.accept();
    await page.getByRole("button", { name: "对接", exact: true }).click();
    return socket;
}

const card = (page: Page, name: string) => page.getByRole("region", { name, exact: true });
const saveButton = (page: Page) => page.getByRole("button", { name: "保存", exact: true });

test("工程师只看得到状态，不去读设置", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.integration = {
            config_error: null,
            opcua: { endpoint: "opc.tcp://0.0.0.0:4840", sessions: 2, error: null },
            mes: null,
            plc: null,
        };
        await open(page, fake, "engineer");
        await expect(page.getByTestId("admin-only")).toBeVisible();
        await expect(page.getByTestId("status-opcua")).toContainText("连着 2 个客户端");
        await expect(page.getByTestId("status-off")).toHaveText(["没打开", "没打开"]); // MES、PLC
        await expect(page.getByLabel("设备名")).toHaveCount(0);
        await expect(saveButton(page)).toHaveCount(0);
        // 状态一直在读：开始时没打开的，打开以后看得到。
        fake.integration = {
            ...fake.integration,
            opcua: { endpoint: "opc.tcp://0.0.0.0:4840", sessions: 0, error: "port in use" },
        };
        await expect(page.getByTestId("status-opcua")).toContainText("port in use");
    } finally {
        await fake.dispose();
    }
});

test("第一次填：填错的写在那一格旁边，保存以后口令不再显示", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        await open(page, fake, "admin");
        await expect(page.getByLabel("设备名")).toHaveValue("");
        await expect(saveButton(page)).toBeDisabled();
        await page.getByLabel("把每件的结果发给 MES").check();
        await page.getByLabel("地址").fill("192.168.1.50/api");
        await page.getByRole("button", { name: "加一个" }).click();
        await page.getByLabel("第 1 个请求头的名字").fill("Authorization");
        await saveButton(page).click();
        await expect(page.getByTestId("link-message")).toHaveText("有 3 处没填对");
        await expect(page.getByLabel("地址")).toHaveAttribute("aria-invalid", "true");
        await expect(page.getByText("要以 http:// 开头")).toBeVisible();
        expect(fake.integrationSaves).toEqual([]);

        await page.getByLabel("设备名").fill("AOI-01");
        await page.getByLabel("地址").fill(SAVED.mes.url);
        await expect(page.getByTestId("link-message")).toHaveText("有 1 处没填对");
        await page.getByLabel("第 1 个请求头的值").fill("Bearer h-secret");
        await page.getByLabel("打开 OPC UA 服务器").check();
        await page.getByLabel("从哪里能连").selectOption("全部网口");
        await saveButton(page).click();
        await expect(page.getByTestId("link-message")).toHaveText("已保存，已经生效");
        expect(fake.integrationSaves).toEqual([
            { content: SAVED, ifMatch: undefined, ifNoneMatch: "*" },
        ]);
        const value = page.getByLabel("第 1 个请求头的值");
        await expect(value).toHaveValue("");
        await expect(value).toHaveAttribute("placeholder", "已保存，不改就空着");
        await expect(saveButton(page)).toBeDisabled();

        // 再改一处：没改的口令写 null，带上一次存的版本。
        await card(page, "OPC UA").getByLabel("端口").fill("4841");
        await saveButton(page).click();
        await expect(page.getByTestId("link-message")).toHaveText("已保存，已经生效");
        expect(fake.integrationSaves[1]).toMatchObject({
            content: { opcua: { port: 4841 }, mes: { headers: { Authorization: null } } },
            ifMatch: '"cfg-1"',
        });

        // 服务挑出来的错。
        fake.integrationReplies.push({
            status: 400,
            body: { error: { code: "InvalidArgument", message: "'mes.url' is odd" } },
        });
        await card(page, "OPC UA").getByLabel("端口").fill("4842");
        await saveButton(page).click();
        await expect(page.getByTestId("link-message")).toContainText("'mes.url' is odd");
        await page.getByRole("button", { name: "撤销改动" }).click();
        await expect(card(page, "OPC UA").getByLabel("端口")).toHaveValue("4841");
    } finally {
        await fake.dispose();
    }
});

test("别人先改了：没在改的跟着变，正在改的说清楚，存不上", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.changeIntegration(SAVED);
        await open(page, fake, "admin");
        await expect(page.getByLabel("设备名")).toHaveValue("AOI-01");
        fake.changeIntegration({ ...SAVED, device: "AOI-02" });
        await expect(page.getByLabel("设备名")).toHaveValue("AOI-02");

        await page.getByLabel("设备名").fill("AOI-03");
        fake.changeIntegration({ ...SAVED, device: "AOI-04" });
        await expect(page.getByTestId("link-stale")).toBeVisible();
        await expect(page.getByLabel("设备名")).toHaveValue("AOI-03");
        await expect(saveButton(page)).toBeDisabled();
        await page.getByRole("button", { name: "丢掉我的改动，重新读" }).click();
        await expect(page.getByLabel("设备名")).toHaveValue("AOI-04");
        await expect(page.getByTestId("link-stale")).toHaveCount(0);

        // 推送还没到就点了保存。
        await page.getByLabel("设备名").fill("AOI-05");
        fake.integrationConfig = { ...fake.integrationConfig, revision: "newer" };
        await saveButton(page).click();
        await expect(page.getByTestId("link-stale")).toBeVisible();
    } finally {
        await fake.dispose();
    }
});

test("没保存就离开先问；登录失效时改动留着，重新登录接着存", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.changeIntegration(SAVED);
        const socket = await open(page, fake, "admin");
        await page.getByLabel("设备名").fill("AOI-09");
        await page.getByRole("button", { name: "运行", exact: true }).click();
        const dialog = page.getByTestId("confirm-dialog");
        await expect(dialog).toContainText("对接设置有改动还没保存");
        await dialog.getByRole("button", { name: "取消" }).click();
        await expect(page.getByLabel("设备名")).toHaveValue("AOI-09");

        fake.tokens.delete("tok");
        socket.close(4401);
        await login(page, "li", "li-pass");
        await fake.accept();
        await expect(page.getByLabel("设备名")).toHaveValue("AOI-09");
        await saveButton(page).click();
        await expect(page.getByTestId("link-message")).toHaveText("已保存，已经生效");

        await page.getByLabel("设备名").fill("AOI-10");
        await page.getByRole("button", { name: "运行", exact: true }).click();
        await dialog.getByRole("button", { name: "丢掉改动" }).click();
        await page.getByRole("button", { name: "对接", exact: true }).click();
        await expect(page.getByLabel("设备名")).toHaveValue("AOI-09");
    } finally {
        await fake.dispose();
    }
});

test("文件有错时说原因，重新填一份就好", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.integrationConfig = { revision: "bad", content: null };
        fake.integrationProblem = {
            code: "InvalidArgument",
            message: "unknown key 'tokn'",
        };
        fake.integration = {
            config_error: "unknown key 'tokn'",
            opcua: null,
            mes: null,
            plc: null,
        };
        await open(page, fake, "admin");
        await expect(page.getByTestId("config-error")).toContainText("unknown key 'tokn'");
        await page.getByLabel("设备名").fill("AOI-01");
        fake.integration = { config_error: null, opcua: null, mes: null, plc: null };
        await saveButton(page).click();
        await expect(page.getByTestId("config-error")).toHaveCount(0);
        expect(fake.integrationSaves[0]?.ifMatch).toBe('"bad"');
    } finally {
        await fake.dispose();
    }
});

test("测试消息：先问，用没保存的设置，三种结果", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.changeIntegration(SAVED);
        await open(page, fake, "admin");
        await page.getByLabel("地址").fill("http://mes-2/api?key=1");
        await card(page, "OPC UA").getByLabel("端口").fill("x"); // 和 MES 无关的没填好也能试
        const ask = page.getByRole("button", { name: "发一条测试消息" });
        const result = page.getByTestId("mes-test-result");
        const dialog = page.getByTestId("confirm-dialog");
        await ask.click();
        await expect(dialog).toContainText("会真的给 http://mes-2/api 发一条测试数据");
        await dialog.getByRole("button", { name: "取消" }).click();
        expect(fake.mesTests).toEqual([]);

        const send = async () => {
            await ask.click();
            await dialog.getByRole("button", { name: "发送" }).click();
        };
        await send();
        await expect(result).toHaveText("MES 收下了，用了 38 毫秒");
        expect(fake.mesTests).toEqual([
            {
                format: SAVED.format,
                version: 1,
                device: "AOI-01",
                mes: {
                    ...SAVED.mes,
                    url: "http://mes-2/api?key=1",
                    headers: { Authorization: null },
                },
            },
        ]);
        expect(fake.integrationSaves).toEqual([]);

        fake.mesTestReply.body = { outcome: "rejected", elapsed_ms: 5, message: "HTTP 422: no" };
        await send();
        await expect(result).toHaveText("连上了，但是 MES 不收：HTTP 422: no");
        fake.mesTestReply.body = { outcome: "failed", elapsed_ms: 5, message: "HTTP 503" };
        await send();
        await expect(result).toHaveText("没发成：HTTP 503");
        await page.getByLabel("地址").fill("http://mes-3/api");
        await expect(result).toHaveCount(0);
        fake.mesTestReply = {
            status: 409,
            body: { error: { code: "FailedPrecondition", reason: "test_running", message: "" } },
        };
        await send();
        await expect(page.getByTestId("link-message")).toContainText("上一条测试消息还没有结果");
    } finally {
        await fake.dispose();
    }
});

test("PLC 触发拍照：填地址、勾工位、看寄存器，拍照方式不对的工位提醒，状态写着每个工位", async ({
    page,
}) => {
    const fake = await FakeStation.start(["top", "side"]);
    try {
        fake.run.stations[0]!.trigger = "command";
        await open(page, fake, "admin");
        const plc = card(page, "PLC 触发拍照");
        await expect(plc.getByTestId("status-off")).toHaveText("没打开");
        await page.getByLabel("设备名").fill("AOI-01");
        await plc.getByLabel("从 PLC 收拍照信号").check();
        await saveButton(page).click();
        await expect(page.getByTestId("link-message")).toHaveText("有 2 处没填对");
        await expect(plc.getByLabel("PLC 的 IP")).toHaveAttribute("aria-invalid", "true");

        await plc.getByLabel("PLC 的 IP").fill("192.168.1.20");
        // 按勾的先后排寄存器。
        await plc.getByLabel("side").check();
        await expect(plc.getByTestId("plc-station-side")).toContainText("触发号 100，状态 201~204");
        await expect(plc.getByTestId("plc-station-side")).toContainText("不是等信号拍照的");
        await plc.getByLabel("top").check();
        await expect(plc.getByTestId("plc-station-top")).toContainText("触发号 101，状态 205~208");
        await expect(plc.getByTestId("plc-station-top")).not.toContainText("不是等信号拍照的");
        await plc.getByLabel("状态起始寄存器").fill("101");
        await expect(plc.getByLabel("状态起始寄存器")).toHaveAttribute("aria-invalid", "true");
        await plc.getByLabel("状态起始寄存器").fill("200");
        // “更多”里填错的，保存时自己展开。
        await plc.getByText("更多").click();
        await plc.getByLabel("单元标识").fill("300");
        await plc.getByText("更多").click();
        await saveButton(page).click();
        await expect(page.getByTestId("link-message")).toHaveText("有 1 处没填对");
        await expect(plc.getByLabel("单元标识")).toBeVisible();
        await plc.getByLabel("单元标识").fill("1");
        expect(fake.integrationSaves).toEqual([]);
        await saveButton(page).click();
        await expect(page.getByTestId("link-message")).toHaveText("已保存，已经生效");
        expect(fake.integrationSaves[0]!.content).toMatchObject({
            device: "AOI-01",
            plc: {
                enabled: true,
                host: "192.168.1.20",
                port: 502,
                unit_id: 1,
                command_address: 100,
                status_address: 200,
                stations: ["side", "top"],
            },
        });

        fake.integration = { ...fake.integration, plc: PLC_STATE };
        await expect(plc.getByTestId("status-plc")).toContainText("PLC 已连接，等拍照信号");
        const rows = plc.getByTestId("plc-stations").locator("tbody tr");
        await expect(rows).toHaveText([
            "top12871286拍完了，正在检测09:21:30",
            "side12861286没拍：上一件还没做完09:21:29",
            "old—0——",
        ]);
        fake.integration = {
            ...fake.integration,
            plc: { ...PLC_STATE, connected: false, error: "cannot connect: timed out" },
        };
        await expect(plc.getByTestId("status-plc")).toContainText("PLC 连不上，正在重试");
        await expect(plc.getByTestId("status-plc")).toContainText("timed out");
        // 运行画面上也写。
        await page.getByRole("button", { name: "运行", exact: true }).click();
        await expect(page.getByTestId("integration-plc")).toContainText("PLC 连不上");
    } finally {
        await fake.dispose();
    }
});

for (const viewport of [
    { width: 1366, height: 768 },
    { width: 1920, height: 1080 },
]) {
    test(`截图：对接页 ${viewport.width}×${viewport.height}`, async ({ page }, testInfo) => {
        const fake = await FakeStation.start(["top", "side", "label"]);
        try {
            fake.changeIntegration({
                ...SAVED,
                opcua: { ...SAVED.opcua, listen: "192.168.1.10" },
                mes: { ...SAVED.mes, success: { pointer: "/result/code", equals: 0 } },
                plc: {
                    host: "192.168.1.20",
                    command_address: 100,
                    status_address: 200,
                    stations: ["top", "side", "old"],
                },
            });
            fake.run.stations[0]!.trigger = "command";
            fake.integration = {
                config_error: null,
                opcua: { endpoint: "opc.tcp://192.168.1.10:4840", sessions: 2, error: null },
                mes: {
                    url: SAVED.mes.url,
                    state: "retrying",
                    pending: 37,
                    sent: 35975,
                    rejected: 2,
                    last_sent_at: "2026-12-11T09:21:04.900+08:00",
                    last_error: {
                        time: "2026-12-11T09:21:30.000+08:00",
                        record: 1024,
                        message: "no reply: Could not establish connection",
                    },
                },
                plc: PLC_STATE,
            };
            await page.setViewportSize(viewport);
            await open(page, fake, "admin");
            await expect(page.getByLabel("网口的 IP")).toHaveValue("192.168.1.10");
            await expect(page.getByTestId("status-mes")).toContainText("积压 37 条");
            await page.evaluate(async () => {
                await document.fonts.ready;
            });
            // 横着不用滚，顶栏不换行。
            const main = page.locator("main");
            expect(await main.evaluate((e) => e.scrollWidth - e.clientWidth)).toBe(0);
            expect((await page.locator(".top-bar").boundingBox())!.height).toBeLessThan(70);
            const name = (part: string) =>
                testInfo.outputPath(`link-${viewport.width}x${viewport.height}${part}.png`);
            await page.screenshot({ path: name("") });
            await card(page, "PLC 触发拍照").scrollIntoViewIfNeeded();
            await expect(page.getByTestId("plc-stations")).toBeInViewport();
            await page.screenshot({ path: name("-plc") });
            await page.getByLabel("设备名").fill("");
            await page.getByLabel("地址").fill("https://mes/api");
            await page.getByRole("button", { name: "加一个" }).click();
            await saveButton(page).click();
            await page.getByRole("button", { name: "发一条测试消息" }).scrollIntoViewIfNeeded();
            await expect(saveButton(page)).toBeInViewport();
            await page.screenshot({ path: name("-wrong") });
        } finally {
            await fake.dispose();
        }
    });
}

test("真服务：运行中打开 MES、关掉再打开，一件不丢，口令只在文件里", async ({ page }) => {
    const received: { record: number; device: string; auth: string | undefined }[] = [];
    const mes = createServer((req, res) => {
        let body = "";
        req.on("data", (chunk) => (body += chunk));
        req.on("end", () => {
            const { record, device } = JSON.parse(body) as { record: number; device: string };
            received.push({ record, device, auth: req.headers.authorization });
            res.end();
        });
    });
    await new Promise<void>((resolve) => mes.listen(0, "127.0.0.1", resolve));
    const violations = watchPolicyViolations(page);
    const server = await TestStation.start([GRAY_STATION]);
    try {
        server.addUser(ADMIN, "admin");
        await server.restart();
        await page.goto(server.url());
        await page.getByRole("button", { name: "登录" }).click();
        await login(page, ADMIN.name, ADMIN.password);
        await page.getByRole("button", { name: "开始运行" }).click();
        await expect(page.getByTestId("run-state")).toHaveText("运行中");

        await page.getByRole("button", { name: "对接", exact: true }).click();
        await page.getByLabel("设备名").fill("一号机");
        await page
            .getByLabel("地址")
            .fill(`http://127.0.0.1:${(mes.address() as AddressInfo).port}/api`);
        await page.getByRole("button", { name: "加一个" }).click();
        await page.getByLabel("第 1 个请求头的名字").fill("Authorization");
        await page.getByLabel("第 1 个请求头的值").fill("Bearer h-secret");
        await page.getByRole("button", { name: "发一条测试消息" }).click();
        await page.getByRole("button", { name: "发送" }).click();
        await expect(page.getByTestId("mes-test-result")).toContainText("MES 收下了");
        expect(received).toEqual([{ record: 0, device: "一号机", auth: "Bearer h-secret" }]);

        const enabled = page.getByLabel("把每件的结果发给 MES");
        const save = async () => {
            await saveButton(page).click();
            await expect(page.getByTestId("link-message")).toHaveText("已保存，已经生效");
        };
        await enabled.check();
        await save();
        await expect(page.getByTestId("status-mes")).toContainText("MES 正常");
        await expect.poll(() => received.length).toBeGreaterThan(10);
        await enabled.uncheck();
        await save();
        await expect(page.getByTestId("status-mes")).toHaveCount(0);
        const paused = received.length;
        await page.waitForTimeout(1000);
        expect(received.length).toBe(paused);
        await enabled.check();
        await save();
        await expect.poll(() => received.length).toBeGreaterThan(paused + 15);
        const ids = received.slice(1).map((m) => m.record);
        const unique = [...new Set(ids)];
        const first = ids[0]!;
        expect(unique).toEqual(unique.map((_, i) => first + i));
        expect(received.every((m) => m.auth === "Bearer h-secret")).toBe(true);

        const file = path.join(server.dir, "data", "integration.json");
        expect(readFileSync(file, "utf8")).toContain("Bearer h-secret");
        // 刷新以后也读不回来。
        await page.reload();
        await page.getByRole("button", { name: "对接", exact: true }).click();
        await expect(page.getByLabel("第 1 个请求头的值")).toHaveAttribute(
            "placeholder",
            "已保存，不改就空着",
        );
        expect(await page.content()).not.toContain("h-secret");
        expect(violations).toEqual([]);
    } finally {
        await server.dispose();
        mes.closeAllConnections();
        await new Promise((resolve) => mes.close(resolve));
    }
});
