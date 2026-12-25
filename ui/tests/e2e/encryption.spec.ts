// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “对接”页里的加密（接口文档 3.16、3.29）：网页加密的开关和证书、MES 只认的证书、OPC UA 信任的客户端。
// 最后一个用真的 oi_station：打开以后从 https:// 登录、看画面，只收加密的以后旧地址自动转过去。

import { readFileSync } from "node:fs";
import { expect, type Page, test } from "@playwright/test";
import type { Role } from "../../src/api/types";
import { certificate, FakeStation, opcuaState } from "./fakeStation";
import { login } from "./pages";
import { ADMIN, GRAY_STATION, lanAddress, TestStation } from "./station";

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
        security: "optional",
    },
    mes: { enabled: true, url: "https://192.168.1.50:8443/api", timeout_ms: 5000 },
};

async function open(page: Page, fake: FakeStation, role: Role) {
    fake.tokens.set("tok", { user: "li", role });
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "对接", exact: true }).click();
}

const card = (page: Page, name: string) => page.getByRole("region", { name, exact: true });
const saveWeb = (page: Page) => page.getByRole("button", { name: "保存网页加密" });
const dialogOf = (page: Page, name: string) => page.getByRole("dialog", { name });

test("网页加密：打开、换端口、只收加密的先问，端口没起来就不关旧地址", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        await open(page, fake, "admin");
        const web = card(page, "网页加密");
        await expect(web.getByTestId("status-https")).toHaveText("没打开");
        await expect(saveWeb(page)).toBeDisabled();
        await web.getByLabel("打开网页加密").check();
        await web.getByLabel("加密的端口").fill("0");
        await saveWeb(page).click();
        await expect(web.getByLabel("加密的端口")).toHaveAttribute("aria-invalid", "true");
        expect(fake.httpsSaves).toEqual([]);

        // 没保存就离开先问。
        await page.getByRole("button", { name: "运行", exact: true }).click();
        const confirm = page.getByTestId("confirm-dialog");
        await confirm.getByRole("button", { name: "取消" }).click();

        await web.getByLabel("加密的端口").fill("9443");
        await saveWeb(page).click();
        await expect(web.getByTestId("https-message")).toHaveText("已保存，已经生效");
        expect(fake.httpsSaves).toEqual([{ enabled: true, port: 9443, http: "allow" }]);
        await expect(web.getByTestId("status-https")).toContainText("网页加密正常");
        await expect(web.getByRole("link", { name: "https://AOI-01:9443/" })).toBeVisible();
        await expect(web.getByTestId("web-certificate")).toContainText("AOI-01、192.168.1.20");
        await expect(saveWeb(page)).toBeDisabled();

        // 只收加密的：先问；分两步存，端口没起来就停在第一步。
        fake.httpsPortBusy = true;
        await web.getByLabel("别的电脑用 http://").selectOption("不能用，自动转到加密的地址");
        await saveWeb(page).click();
        await expect(confirm).toContainText("别的电脑只能用加密的地址打开");
        await confirm.getByRole("button", { name: "保存" }).click();
        await expect(web.getByTestId("https-message")).toContainText("http:// 还开着");
        await expect(web.getByTestId("status-https")).toContainText("port 8643 is in use");
        expect(fake.https.http).toBe("allow");
        fake.httpsPortBusy = false;
        await saveWeb(page).click();
        await confirm.getByRole("button", { name: "保存" }).click();
        await expect(web.getByTestId("https-message")).toHaveText("已保存，已经生效");
        expect(fake.httpsSaves.slice(-2)).toEqual([
            { enabled: true, port: 9443, http: "allow" },
            { enabled: true, port: 9443, http: "redirect" },
        ]);

        // 服务挑出来的错。
        fake.httpsReplies.push({
            status: 400,
            body: { error: { code: "InvalidArgument", message: "'port' is the http port" } },
        });
        await web.getByLabel("加密的端口").fill("9444");
        await saveWeb(page).click();
        await expect(web.getByTestId("https-message")).toContainText("'port' is the http port");
        await web.getByRole("button", { name: "不改了" }).click();
        await expect(web.getByLabel("加密的端口")).toHaveValue("9443");
    } finally {
        await fake.dispose();
    }
});

test("网页加密的设置文件坏了：不用改什么，直接保存就换成好的", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.https = { ...fake.https, error: "https.json: 'port' must be 1..65535" };
        await open(page, fake, "admin");
        const web = card(page, "网页加密");
        await expect(web.getByTestId("status-https")).toContainText("网页加密没启动起来");
        await saveWeb(page).click();
        await expect(web.getByTestId("https-message")).toHaveText("已保存，已经生效");
        expect(fake.httpsSaves).toEqual([{ enabled: false, port: 8643, http: "allow" }]);
        await expect(web.getByTestId("status-https")).toHaveText("没打开");
        await expect(saveWeb(page)).toBeDisabled();
    } finally {
        await fake.dispose();
    }
});

test("网页的证书：下载、重新生成、导入两种文件，导入不成说原因", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.https = {
            ...fake.https,
            enabled: true,
            running: true,
            certificate: {
                ...certificate("AOI-01", { names: ["AOI-01", "192.168.1.7", "localhost"] }),
                source: "generated",
            },
        };
        await open(page, fake, "admin");
        const web = card(page, "网页加密");
        await expect(web.getByText("192.168.1.20 不在证书上")).toBeVisible();
        const [download] = await Promise.all([
            page.waitForEvent("download"),
            web.getByRole("button", { name: "下载证书" }).click(),
        ]);
        expect(download.suggestedFilename()).toBe("OpenInspect.crt");
        expect(readFileSync(await download.path(), "utf8")).toBe(fake.https.certificate!.pem);

        await web.getByRole("button", { name: "重新生成…" }).click();
        const generate = dialogOf(page, "生成网页的证书");
        const names = generate.getByLabel("名字和 IP，一行一个");
        await expect(names).toHaveValue("AOI-01\n192.168.1.20");
        await names.fill("");
        await expect(generate.getByRole("button", { name: "生成" })).toBeDisabled();
        await names.fill("AOI-01, 192.168.1.20\naoi.local");
        await generate.getByRole("button", { name: "生成" }).click();
        await expect(web.getByTestId("web-certificate")).toContainText("aoi.local");
        await expect(web.getByText("不在证书上")).toHaveCount(0);

        await web.getByRole("button", { name: "导入…" }).click();
        const imported = dialogOf(page, "导入网页的证书");
        const submit = imported.getByRole("button", { name: "导入", exact: true });
        await expect(submit).toBeDisabled();
        const pfx = Buffer.from([0x30, 0x82, 0xff, 0x00]);
        const upload = (name: string, buffer: Buffer) => ({
            name,
            mimeType: "application/octet-stream",
            buffer,
        });
        await imported.getByLabel("证书文件").setInputFiles(upload("aoi.pfx", pfx));
        await imported.getByLabel("密码（没有就空着）").fill("wrong");
        fake.httpsReplies.push({
            status: 400,
            body: { error: { code: "InvalidArgument", reason: "bad_password", message: "" } },
        });
        await submit.click();
        await expect(imported.getByRole("alert")).toHaveText("密码不对，或者这个文件要密码");
        await imported.getByLabel("证书和私钥两个文件").check();
        await expect(submit).toBeDisabled();
        const key = "-----BEGIN PRIVATE KEY-----\nAA==\n-----END PRIVATE KEY-----\n";
        await imported.getByLabel("证书", { exact: true }).setInputFiles(upload("aoi.cer", pfx));
        await imported.getByLabel("私钥", { exact: true }).setInputFiles(upload("aoi.key", pfx));
        await submit.click();
        await expect(imported.getByRole("alert")).toContainText("私钥文件看不懂");
        await imported
            .getByLabel("私钥", { exact: true })
            .setInputFiles(upload("aoi.key", Buffer.from(key)));
        await imported.getByLabel("密码（没有就空着）").fill("");
        await submit.click();
        await expect(web.getByText("现在用的是导入的证书")).toBeVisible();
        expect(fake.httpsCertificates).toEqual([
            { generate: { names: ["AOI-01", "192.168.1.20", "aoi.local"] } },
            { import: { pkcs12: pfx.toString("base64"), password: "wrong" } },
            {
                import: {
                    certificate: `-----BEGIN CERTIFICATE-----\n${pfx.toString("base64")}\n-----END CERTIFICATE-----\n`,
                    private_key: key,
                    password: "",
                },
            },
        ]);
    } finally {
        await fake.dispose();
    }
});

test("操作工只看状态；不带加密的版本写明；证书快过期时运行画面提醒", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        const soon = new Date(Date.now() + 5.5 * 24 * 3600 * 1000).toISOString();
        fake.https = {
            ...fake.https,
            enabled: true,
            running: true,
            certificate: { ...certificate("aoi", { not_after: soon }), source: "imported" },
        };
        await open(page, fake, "viewer");
        const web = card(page, "网页加密");
        await expect(web.getByTestId("status-https")).toHaveText("网页加密的证书还有 5 天过期");
        await expect(web.getByRole("button")).toHaveText(["下载证书"]);
        await page.getByRole("button", { name: "运行", exact: true }).click();
        await expect(page.getByTestId("integration-https")).toContainText("还有 5 天过期");

        fake.https = { ...fake.https, supported: false, enabled: false, certificate: null };
        await page.getByRole("button", { name: "对接", exact: true }).click();
        await expect(web.getByTestId("https-unsupported")).toBeVisible();
    } finally {
        await fake.dispose();
    }
});

test("MES 的证书：看一眼，核对以后只认它；连不上时能从文件选", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.changeIntegration(SAVED);
        await open(page, fake, "admin");
        const mes = card(page, "MES");
        const choice = mes.getByTestId("mes-certificate-choice");
        await expect(choice).toContainText("按这台电脑信任的证书机构检查");
        const see = choice.getByRole("button", { name: "看 MES 的证书…" });
        await see.click();
        const dialog = dialogOf(page, "MES 的证书");
        await expect(dialog.getByRole("alert")).toContainText("connection refused");
        await expect(dialog.getByRole("button", { name: "只认这张证书" })).toHaveCount(0);
        const file = Buffer.from("-----BEGIN CERTIFICATE-----\nAA==\n-----END CERTIFICATE-----\n");
        await dialog.getByLabel("也可以选 MES 那边给的证书文件").setInputFiles({
            name: "ca.crt",
            mimeType: "application/x-x509-ca-cert",
            buffer: file,
        });
        await expect(dialog).toHaveCount(0);
        await expect(choice).toContainText("只认选好的那一张");

        const found = certificate("mes.factory.local");
        fake.mesCertificate = {
            certificate: found,
            trusted_by_system: false,
            problem: "self-signed certificate",
        };
        await see.click();
        await expect(dialog.getByTestId("mes-certificate")).toContainText(found.sha256);
        await expect(dialog.getByTestId("mes-trust")).toContainText("self-signed certificate");
        await dialog.getByRole("button", { name: "只认这张证书" }).click();
        await page.getByRole("button", { name: "保存", exact: true }).click();
        await expect(page.getByTestId("link-message")).toHaveText("已保存，已经生效");
        expect(fake.integrationSaves[0]!.content).toEqual({
            ...SAVED,
            mes: { ...SAVED.mes, certificate: found.pem },
        });
        await see.click();
        await expect(dialog.getByTestId("mes-trust")).toHaveText("就是现在只认的那一张。");
        await dialog.getByRole("button", { name: "关闭" }).click();
        await choice.getByRole("button", { name: "改回按证书机构检查" }).click();
        await expect(choice).toContainText("按这台电脑信任的证书机构检查");
        // 换成 http 就没有这一块。
        await mes.getByLabel("地址").fill("http://mes/api");
        await expect(choice).toHaveCount(0);
    } finally {
        await fake.dispose();
    }
});

test("OPC UA：选加密，来连过的客户端点一下就信任，再取消", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.changeIntegration({ ...SAVED, opcua: { ...SAVED.opcua, security: undefined } });
        fake.integration = { ...fake.integration, opcua: opcuaState() };
        await open(page, fake, "admin");
        const opcua = card(page, "OPC UA");
        const certificates = opcua.getByRole("button", { name: "证书和信任的客户端…" });
        await expect(opcua.getByText("不加密时，只在设备专用的网络里用")).toBeVisible();
        await opcua.getByLabel("加密", { exact: true }).selectOption("只有加密的能连");
        await expect(certificates).toHaveCount(0); // 存了才有
        await page.getByRole("button", { name: "保存", exact: true }).click();
        await expect(page.getByTestId("link-message")).toHaveText("已保存，已经生效");
        expect(fake.integrationSaves[0]!.content).toMatchObject({
            opcua: { security: "required" },
        });

        await certificates.click();
        const dialog = dialogOf(page, "OPC UA 的证书和客户端");
        const waiting = dialog.getByRole("region", { name: "想连的客户端" });
        const trusted = dialog.getByRole("region", { name: "信任的客户端", exact: true });
        await expect(waiting).toContainText("让 PLC 连一次");
        // 开着对话框，PLC 来连。
        const plc = certificate("PLC_1");
        fake.opcuaClients = {
            trusted: [],
            rejected: [
                {
                    certificate: plc,
                    application_uri: "urn:PLC_1:S7-1500",
                    time: "2026-12-25T09:12:31.000+08:00",
                },
            ],
        };
        fake.integration = { ...fake.integration, opcua: opcuaState({ rejected_clients: 1 }) };
        await expect(waiting).toContainText("urn:PLC_1:S7-1500");
        await expect(waiting).toContainText(plc.sha256);
        await waiting.getByRole("button", { name: "信任" }).click();
        await expect(trusted).toContainText("CN=PLC_1");
        await expect(waiting).toContainText("没有。");

        await trusted.getByRole("button", { name: "不再信任" }).click();
        const confirm = page.getByTestId("confirm-dialog");
        await expect(confirm).toContainText("CN=PLC_1 会马上断开");
        await confirm.getByRole("button", { name: "不再信任" }).click();
        await expect(trusted).toContainText("还没有。");

        // 先导入证书文件。
        await dialog.getByLabel("也可以先导入客户端的证书文件").setInputFiles({
            name: "plc.der",
            mimeType: "application/octet-stream",
            buffer: Buffer.from([0x30, 0x01]),
        });
        await expect(trusted).toContainText("urn:imported");

        const own = dialog.getByRole("region", { name: "服务器的证书" });
        const [download] = await Promise.all([
            page.waitForEvent("download"),
            own.getByRole("button", { name: "下载证书" }).click(),
        ]);
        expect(download.suggestedFilename()).toBe("OpenInspect-OPCUA.der");
        const before = fake.opcuaCertificate.sha256;
        await own.getByRole("button", { name: "重新生成…" }).click();
        await confirm.getByRole("button", { name: "重新生成" }).click();
        await expect(own).not.toContainText(before);
        await expect(own).toContainText(fake.opcuaCertificate.sha256);
        await dialog.getByRole("button", { name: "关闭" }).click();
        await expect(opcua.getByTestId("opcua-rejected")).toContainText("有 1 个客户端来连过");
        await expect(opcua.getByTestId("status-opcua")).toContainText("1 个没被信任");
    } finally {
        await fake.dispose();
    }
});

for (const viewport of [
    { width: 1366, height: 768 },
    { width: 1920, height: 1080 },
]) {
    test(`截图：加密 ${viewport.width}×${viewport.height}`, async ({ page }, testInfo) => {
        const fake = await FakeStation.start(["top"]);
        try {
            const names = ["AOI-01", "192.168.1.20", "10.10.8.31", "localhost", "127.0.0.1", "::1"];
            fake.changeIntegration(SAVED);
            fake.integration = {
                ...fake.integration,
                opcua: opcuaState({ sessions: 1, security: "optional", rejected_clients: 1 }),
            };
            fake.https = {
                ...fake.https,
                enabled: true,
                running: true,
                certificate: { ...certificate("AOI-01", { names }), source: "generated" },
            };
            const client = (name: string) => ({
                certificate: certificate(name),
                application_uri: `urn:${name}:OPCUA`,
                time: "2026-12-25T09:12:31.000+08:00",
            });
            fake.opcuaClients = { trusted: [client("PLC_1")], rejected: [client("UaExpert")] };
            fake.mesCertificate = {
                certificate: certificate("mes.factory.local", { names: ["mes.factory.local"] }),
                trusted_by_system: false,
                problem: "self-signed certificate",
            };
            await page.setViewportSize(viewport);
            await open(page, fake, "admin");
            const name = (part: string) =>
                testInfo.outputPath(`encryption-${viewport.width}x${viewport.height}-${part}.png`);
            const web = card(page, "网页加密");
            await expect(web.getByTestId("web-certificate")).toBeVisible();
            await page.evaluate(async () => {
                await document.fonts.ready;
            });
            const main = page.locator("main");
            expect(await main.evaluate((e) => e.scrollWidth - e.clientWidth)).toBe(0);
            await page.screenshot({ path: name("top") });
            await web.getByRole("button", { name: "导入…" }).scrollIntoViewIfNeeded();
            await page.screenshot({ path: name("web") });
            await web.getByRole("button", { name: "导入…" }).click();
            await page.screenshot({ path: name("import") });
            await page.keyboard.press("Escape");
            await page.getByRole("button", { name: "看 MES 的证书…" }).click();
            await expect(page.getByTestId("mes-certificate")).toBeVisible();
            await page.screenshot({ path: name("mes") });
            await page.keyboard.press("Escape");
            await page.getByRole("button", { name: "证书和信任的客户端…" }).click();
            await expect(page.getByTestId("opcua-certificate")).toBeVisible();
            await page.screenshot({ path: name("opcua") });
        } finally {
            await fake.dispose();
        }
    });
}

test("真服务：打开加密，从 https 登录看画面，只收加密的以后旧地址自动转过去", async ({
    page,
    browser,
}) => {
    const lan = lanAddress();
    const server = await TestStation.start([GRAY_STATION]);
    // 证书是服务自己生成的，浏览器不认识它。
    const context = await browser.newContext({ ignoreHTTPSErrors: true });
    try {
        server.addUser(ADMIN, "admin");
        await server.restart();
        const { supported } = (await (
            await fetch(`${server.url()}api/v1/https`, {
                headers: { Authorization: `Bearer ${await server.login(ADMIN)}` },
            })
        ).json()) as { supported: boolean };
        if (process.env.CI !== undefined) expect(supported).toBe(true);
        test.skip(!supported, "oi_station was built without OI_WITH_OPENSSL");
        test.skip(lan === null, "this machine has no LAN address");

        // 工控机上打开网页加密。
        await page.goto(server.url());
        await page.getByRole("button", { name: "登录" }).click();
        await login(page, ADMIN.name, ADMIN.password);
        await page.getByRole("button", { name: "开始运行" }).click();
        await page.getByRole("button", { name: "对接", exact: true }).click();
        const web = card(page, "网页加密");
        await web.getByLabel("打开网页加密").check();
        const port = server.port + 1 > 65535 ? server.port - 1 : server.port + 1;
        await web.getByLabel("加密的端口").fill(String(port));
        await saveWeb(page).click();
        await expect(web.getByTestId("status-https")).toContainText("网页加密正常");
        const print = await web.getByTestId("web-certificate").locator(".fingerprint").innerText();

        // 别的电脑从加密的地址打开，画面和结果走 WSS。
        const remote = await context.newPage();
        await remote.goto(`https://${lan}:${port}/`);
        await login(remote, ADMIN.name, ADMIN.password);
        await expect(remote.getByTestId("run-state")).toHaveText("运行中");
        await expect(remote.getByText("已连接", { exact: true })).toBeVisible();

        // 把自己的加密地址当成 MES：看得到同一张证书，只认它以后加密通了（没有这个地址，回 404）。
        await page.getByLabel("设备名").fill("AOI-01");
        await page.getByLabel("地址").fill(`https://127.0.0.1:${port}/api/inspection`);
        await page.getByRole("button", { name: "看 MES 的证书…" }).click();
        const mes = dialogOf(page, "MES 的证书");
        await expect(mes.getByTestId("mes-certificate")).toContainText(print);
        await expect(mes.getByTestId("mes-trust")).toContainText("不信任它");
        const tryMes = async () => {
            await page.getByRole("button", { name: "发一条测试消息" }).click();
            await page.getByRole("button", { name: "发送", exact: true }).click();
        };
        await mes.getByRole("button", { name: "关闭" }).click();
        await tryMes();
        await expect(page.getByTestId("mes-test-result")).toContainText("not trusted");
        await page.getByRole("button", { name: "看 MES 的证书…" }).click();
        await mes.getByRole("button", { name: "只认这张证书" }).click();
        await tryMes();
        await expect(page.getByTestId("mes-test-result")).toContainText("HTTP 404");
        await page.getByRole("button", { name: "撤销改动" }).click();

        // 从加密的地址不能同时换端口和关旧地址。
        const web2 = card(remote, "网页加密");
        await remote.getByRole("button", { name: "对接", exact: true }).click();
        await web2.getByLabel("加密的端口").fill(String(port - 2));
        await web2.getByLabel("别的电脑用 http://").selectOption("不能用，自动转到加密的地址");
        await saveWeb(remote).click();
        await expect(web2.getByTestId("https-message")).toContainText("先换端口");
        await web2.getByRole("button", { name: "不改了" }).click();

        // 别的电脑上开着旧地址；改成只收加密的，刷新就转过去，工控机自己照样能用。
        const old = await context.newPage();
        await old.goto(server.url(lan!));
        await expect(old.getByLabel("用户名")).toBeVisible();
        await web.getByLabel("别的电脑用 http://").selectOption("不能用，自动转到加密的地址");
        await saveWeb(page).click();
        await page.getByTestId("confirm-dialog").getByRole("button", { name: "保存" }).click();
        await expect(web.getByTestId("https-message")).toHaveText("已保存，已经生效");
        await old.reload();
        await expect(old).toHaveURL(`https://${lan}:${port}/`);
        await page.reload();
        await expect(page.getByTestId("run-state")).toHaveText("运行中");
        await expect(remote.getByTestId("disconnected")).toHaveCount(0);

        // 从加密的地址改端口：页面自己换过去。
        const moved = port + 1 > 65535 ? port - 2 : port + 1;
        await web2.getByLabel("加密的端口").fill(String(moved));
        await saveWeb(remote).click();
        await expect(remote.getByTestId("confirm-dialog")).toContainText(
            `https://${lan}:${moved}/`,
        );
        await remote.getByTestId("confirm-dialog").getByRole("button", { name: "保存" }).click();
        await expect(remote).toHaveURL(`https://${lan}:${moved}/`);
        await expect(remote.getByLabel("用户名")).toBeVisible();
    } finally {
        await context.close();
        await server.dispose();
    }
});
