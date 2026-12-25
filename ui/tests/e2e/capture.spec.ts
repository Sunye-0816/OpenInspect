// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 拍照方式（任务 034）：流程页上选、存进工位文件，运行中、别人锁着、别人先改了怎么说；运行画面的“拍一张”和
// 没拍成的原因。最后一个用真的 oi_station：改成等信号，点一次拍一张。

import { readFileSync } from "node:fs";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import type { Role } from "../../src/api/types";
import { cycle, FakeStation, flowFile } from "./fakeStation";
import { login, watchPolicyViolations } from "./pages";
import { ENGINEER, GRAY_STATION, TestStation } from "./station";

const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [],
};

const list = (features: Record<string, string>) =>
    Object.entries(features).map(([name, value]) => ({ name, value }));

async function openFlow(page: Page, fake: FakeStation, role: Role | null) {
    for (const s of fake.run.stations) fake.flows.set(s.id, flowFile(s.id, FLOW));
    if (role !== null) {
        fake.tokens.set("tok", { user: "li", role });
        await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok"));
    }
    await page.goto(fake.url());
    const { socket } = await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    return socket;
}

const modeButton = (page: Page) => page.getByTestId("capture-mode");
const dialog = (page: Page) => page.getByRole("dialog");
const saveButton = (page: Page) => dialog(page).getByRole("button", { name: "保存" });

// 存下来的工位文件里第 n 个工位的相机。
function camera(content: unknown, n = 0): Record<string, unknown> {
    const file = content as { stations: { cameras: Record<string, unknown>[] }[] };
    return file.stations[n]!.cameras[0]!;
}

test("选拍照方式：接线触发、等信号、自己一直拍，存完解锁，别的参数不动", async ({ page }) => {
    const fake = await FakeStation.start(["top", "side"]);
    try {
        fake.run.state = "stopped";
        fake.cameraExtras.set("top", { features: list({ ExposureTime: "5000" }) });
        await openFlow(page, fake, "engineer");
        await expect(modeButton(page)).toHaveText("拍照方式：没选过");
        await modeButton(page).click();
        await expect(page.getByTestId("capture-unset")).toBeVisible();
        await expect(saveButton(page)).toBeDisabled();

        // 接线触发要写接在哪。
        await dialog(page).getByLabel("接线触发").check();
        await expect(saveButton(page)).toBeDisabled();
        const line = dialog(page).getByLabel("接在相机的哪个输入点");
        await line.fill("1 号");
        await expect(line).toHaveAttribute("aria-invalid", "true");
        await expect(saveButton(page)).toBeDisabled();
        await line.fill("Line1");
        await saveButton(page).click();
        await expect(dialog(page)).toHaveCount(0);
        await expect(modeButton(page)).toHaveText("拍照方式：接线触发");
        expect(fake.stationFileSaves).toHaveLength(1);
        expect(fake.stationFileSaves[0]!.ifMatch).toBe("fedcba9876543210");
        expect(camera(fake.stationFileSaves[0]!.content)).toEqual({
            driver: "acquire.aravis",
            id: "top",
            features: list({
                ExposureTime: "5000",
                TriggerSelector: "FrameStart",
                TriggerMode: "On",
                TriggerSource: "Line1",
            }),
        });
        expect(camera(fake.stationFileSaves[0]!.content, 1)).toEqual({
            driver: "acquire.aravis",
            id: "side",
        });
        await expect.poll(() => fake.stationFileLock).toBeNull();

        // 再改成等信号：触发的参数去掉，带新的版本。
        await modeButton(page).click();
        await expect(dialog(page).getByLabel("接线触发")).toBeChecked();
        await expect(line).toHaveValue("Line1");
        await dialog(page).getByLabel("等信号拍照").check();
        await saveButton(page).click();
        await expect(modeButton(page)).toHaveText("拍照方式：等信号拍照");
        expect(camera(fake.stationFileSaves[1]!.content)).toEqual({
            driver: "acquire.aravis",
            id: "top",
            features: list({ ExposureTime: "5000" }),
            trigger: "command",
        });

        await modeButton(page).click();
        await dialog(page).getByLabel("连续出图").check();
        await saveButton(page).click();
        await expect(modeButton(page)).toHaveText("拍照方式：连续出图");
        expect(camera(fake.stationFileSaves[2]!.content)).toEqual({
            driver: "acquire.aravis",
            id: "top",
            features: list({ TriggerMode: "Off", ExposureTime: "5000" }),
        });

        // 另一个工位各设各的。
        await page.getByLabel("工位").selectOption("side");
        await expect(modeButton(page)).toHaveText("拍照方式：没选过");
    } finally {
        await fake.dispose();
    }
});

test("运行中不能改，停了才能存；别人锁着、别人先改了说得清楚", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        await openFlow(page, fake, "engineer");
        await modeButton(page).click();
        await dialog(page).getByLabel("等信号拍照").check();
        await expect(page.getByTestId("capture-running")).toHaveText("正在运行，先停止再改。");
        await expect(saveButton(page)).toBeDisabled();
        fake.setRunState("stopped");
        await expect(page.getByTestId("capture-running")).toHaveCount(0);

        fake.lockStationFileAsOther("wang");
        await saveButton(page).click();
        await expect(dialog(page).getByRole("alert")).toHaveText(
            "没存上：wang正在改工位文件，等改完再存。",
        );
        expect(fake.stationFileSaves).toEqual([]);
        expect(fake.stationFileLock?.lock.user).toBe("wang"); // 没去解别人的锁
        fake.stationFileLock = null;

        // 别人先改了，还没收到推送：存不上，锁解开，选的还在。
        const changed = fake.stationFileContent();
        fake.stationFile = { revision: "0123456789abcdef", content: changed };
        await saveButton(page).click();
        await expect(dialog(page).getByRole("alert")).toContainText("没存上：");
        await expect(dialog(page).getByLabel("等信号拍照")).toBeChecked();
        await expect.poll(() => fake.stationFileLock).toBeNull();

        // 收到推送以后按新的内容重新选。
        fake.changeStationFile("wang", {
            ...(changed as object),
            stations: [
                {
                    id: "top",
                    flow: "flows/top.json",
                    cameras: [
                        { driver: "acquire.aravis", id: "top", features: list({ Gain: "3" }) },
                    ],
                },
            ],
        });
        await expect(dialog(page).getByRole("alert")).toHaveCount(0);
        await dialog(page).getByLabel("等信号拍照").check();
        await saveButton(page).click();
        await expect(modeButton(page)).toHaveText("拍照方式：等信号拍照");
        expect(camera(fake.stationFileSaves.at(-1)!.content)).toEqual({
            driver: "acquire.aravis",
            id: "top",
            features: list({ Gain: "3" }),
            trigger: "command",
        });
    } finally {
        await fake.dispose();
    }
});

test("没登录的只看得到是哪一种；正在改流程时先不让改", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.run.state = "stopped";
        fake.cameraExtras.set("top", { trigger: "command" });
        await openFlow(page, fake, null);
        await expect(modeButton(page)).toHaveText("拍照方式：等信号拍照");
        await expect(page.locator("button[data-testid=capture-mode]")).toHaveCount(0);
        fake.users.set("li", { password: "li-pass", role: "engineer" });
        await page.getByRole("button", { name: "登录" }).click();
        await login(page, "li", "li-pass");
        await expect(modeButton(page)).toBeEnabled();
        await page.getByRole("button", { name: "编辑", exact: true }).click();
        await expect(modeButton(page)).toBeDisabled();
    } finally {
        await fake.dispose();
    }
});

test("运行画面：点“拍一张”给信号，没拍成写原因，下一件做完就清掉", async ({ page }) => {
    const fake = await FakeStation.start(["top", "side"]);
    try {
        const top = fake.run.stations[0]!;
        top.trigger = "command";
        top.trigger_ready = true;
        fake.tokens.set("tok", { user: "li", role: "engineer" });
        await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok"));
        await page.goto(fake.url());
        const { socket } = await fake.accept();
        const tile = page.getByTestId("station-top");
        const shoot = page.getByTestId("shoot");
        const missed = page.getByTestId("trigger-missed");
        await expect(shoot).toHaveCount(1); // 相机自己拍的工位没有
        await expect(tile.getByTestId("missed-total")).toHaveText("0");
        await expect(tile.getByTestId("dropped")).toHaveCount(0);
        await shoot.click();
        await expect.poll(() => fake.triggers).toEqual(["top"]);
        await expect(missed).toHaveCount(0);

        const refuse = (reason: string) =>
            fake.triggerReplies.push({
                status: 409,
                body: { error: { code: "FailedPrecondition", reason, message: "refused" } },
            });
        refuse("busy");
        await shoot.click();
        await expect(missed).toHaveText("没拍：上一件还没做完");
        // PLC 给的信号没拍成，也写在这里，带时间。
        socket.sendJson({
            type: "trigger_missed",
            time: "2026-12-11T09:21:36.120+08:00",
            station: "top",
            trigger_id: 7,
            reason: "no_image",
        });
        await expect(missed).toContainText("09:21:36");
        await expect(missed).toContainText("拍了，但是没收到图");
        socket.sendJson({ ...cycle("top", 1, "pass"), trigger_id: 8 });
        await expect(tile.getByTestId("verdict")).toHaveText("OK");
        await expect(missed).toHaveCount(0);

        // 停了以后按不了；PLC 还在给信号，照样写出来。
        fake.setRunState("stopped");
        await expect(shoot).toBeDisabled();
        socket.sendJson({
            type: "trigger_missed",
            time: "2026-12-11T09:25:00.000+08:00",
            station: "top",
            trigger_id: null,
            reason: "not_running",
        });
        await expect(missed).toHaveText("09:25:00 没拍：没在运行");
    } finally {
        await fake.dispose();
    }
});

test("操作员看画面，没有“拍一张”", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.run.stations[0]!.trigger = "command";
        await page.goto(fake.url());
        await fake.accept();
        await expect(page.getByTestId("missed-total")).toBeVisible();
        await expect(page.getByTestId("shoot")).toHaveCount(0);
    } finally {
        await fake.dispose();
    }
});

for (const viewport of [
    { width: 1366, height: 768 },
    { width: 1920, height: 1080 },
]) {
    test(`截图：拍照方式 ${viewport.width}×${viewport.height}`, async ({ page }, testInfo) => {
        const fake = await FakeStation.start(["top"]);
        try {
            fake.run.state = "stopped";
            fake.cameraExtras.set("top", {
                features: list({
                    TriggerMode: "On",
                    TriggerSource: "Line1",
                    TriggerDelay: "200",
                }),
            });
            await page.setViewportSize(viewport);
            await openFlow(page, fake, "engineer");
            await modeButton(page).click();
            const shot = async (part: string) => {
                await expect(saveButton(page)).toBeInViewport();
                const name = `capture-${viewport.width}x${viewport.height}-${part}.png`;
                await page.screenshot({ path: testInfo.outputPath(name) });
            };
            await shot("wire");
            await dialog(page).getByLabel("等信号拍照").check();
            await expect(dialog(page)).toContainText("TriggerDelay 只有接线触发用得上");
            await shot("command");
        } finally {
            await fake.dispose();
        }
    });
}

test("真服务：改成等信号拍照，点一次“拍一张”检测一件", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    const server = await TestStation.start([GRAY_STATION]);
    try {
        await page.goto(server.url());
        await page.getByRole("button", { name: "登录" }).click();
        await login(page, ENGINEER.name, ENGINEER.password);
        await page.getByRole("button", { name: "流程", exact: true }).click();
        await modeButton(page).click();
        await dialog(page).getByLabel("等信号拍照").check();
        await saveButton(page).click();
        await expect(modeButton(page)).toHaveText("拍照方式：等信号拍照");
        const file: unknown = JSON.parse(
            readFileSync(path.join(server.dir, "station.json"), "utf8"),
        );
        expect(camera(file)).toMatchObject({ trigger: "command", driver: "acquire.test_pattern" });

        await page.getByRole("button", { name: "运行", exact: true }).click();
        await page.getByRole("button", { name: "开始运行" }).click();
        await expect(page.getByTestId("run-state")).toHaveText("运行中");
        const shoot = page.getByTestId("shoot");
        const cycles = page.getByTestId("total");
        await expect(shoot).toBeEnabled();
        await page.waitForTimeout(1000);
        await expect(cycles).toHaveText("0"); // 没有信号就不拍
        for (let n = 1; n <= 3; n++) {
            await shoot.click();
            await expect(cycles).toHaveText(String(n));
        }
        await expect(page.getByTestId("preview")).toHaveAttribute("data-seq", "3");
        await expect(page.getByTestId("missed-total")).toHaveText("0");
        await page.getByRole("button", { name: "停止运行" }).click();
        await expect(shoot).toBeDisabled();
        expect(violations).toEqual([]);
    } finally {
        await server.dispose();
    }
});

test("多相机配对窗口显示实测间隔，分别选择输入点，定时拍照同步间隔", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.run.state = "stopped";
        const s = fake.setMulti();
        s.pairing = { window_ms: 50, max_offset_ms: 12.123456, min_interval_ms: 78.06 };
        fake.stationFile = {
            revision: "fedcba9876543210",
            content: {
                version: 2,
                stations: [
                    {
                        id: "top",
                        flow: "flows/top.json",
                        cameras: ["top", "side"].map((input) => ({
                            input,
                            id: input,
                            driver: "acquire.aravis",
                            trigger: "command",
                        })),
                    },
                ],
            },
        };
        await openFlow(page, fake, "engineer");
        await modeButton(page).click();
        await dialog(page).getByLabel("接线触发", { exact: true }).check();
        await expect(dialog(page)).toContainText(
            "上次运行量到：几张图最多差 12.1 毫秒，两件最短隔 78.1 毫秒。建议窗口 13～39 毫秒。",
        );
        await expect(dialog(page)).toContainText("请调小配对窗口");
        await dialog(page).getByLabel("配对窗口（毫秒）").fill("30");
        await dialog(page).getByLabel("top 输入点").fill("Line2");
        await expect(dialog(page).getByLabel("side 输入点")).toHaveValue("Line2");
        await dialog(page).getByLabel("side 输入点").fill("Line 1"); // 多了空格，只标这一个
        await expect(dialog(page).getByLabel("side 输入点")).toHaveAttribute(
            "aria-invalid",
            "true",
        );
        await expect(dialog(page).getByLabel("top 输入点")).toHaveAttribute(
            "aria-invalid",
            "false",
        );
        await expect(saveButton(page)).toBeDisabled();
        await dialog(page).getByLabel("side 输入点").fill("Line1");
        // 单独填过以后，改第一台时不跟着变，哪怕写到一半和它一样。
        await dialog(page).getByLabel("top 输入点").fill("Line1");
        await dialog(page).getByLabel("top 输入点").fill("Line12");
        await expect(dialog(page).getByLabel("side 输入点")).toHaveValue("Line1");
        await saveButton(page).click();
        await expect(modeButton(page)).toContainText("接线触发");
        await modeButton(page).click();
        await expect(dialog(page).getByLabel("side 输入点")).toHaveValue("Line1");
        await dialog(page).getByLabel("定时拍照", { exact: true }).check();
        await dialog(page).getByLabel("拍照间隔（毫秒）").fill("620");
        await saveButton(page).click();
        await expect(modeButton(page)).toContainText("定时拍照");
        expect(fake.stationFileContent()).toMatchObject({
            stations: [
                {
                    cameras: [
                        { software_trigger_interval_ms: 620 },
                        { software_trigger_interval_ms: 620 },
                    ],
                },
            ],
        });
    } finally {
        await fake.dispose();
    }
});

for (const viewport of [
    { width: 1366, height: 768 },
    { width: 1920, height: 1080 },
]) {
    test(`截图：8 台相机接线触发 ${viewport.width}×${viewport.height}`, async ({
        page,
    }, testInfo) => {
        const fake = await FakeStation.start(["top"]);
        try {
            fake.run.state = "stopped";
            const names = ["top", "side_left", "side_right", "front_upper_label", "back"];
            names.push("bottom", "corner_1", "corner_2");
            fake.setMulti(names).pairing = null; // 没用接线触发运行过
            fake.stationFile = {
                revision: "fedcba9876543210",
                content: {
                    version: 2,
                    stations: [
                        {
                            id: "top",
                            flow: "flows/top.json",
                            cameras: names.map((input) => ({
                                input,
                                id: input,
                                driver: "acquire.aravis",
                                trigger: "command",
                            })),
                        },
                    ],
                },
            };
            await page.setViewportSize(viewport);
            await openFlow(page, fake, "engineer");
            await modeButton(page).click();
            await dialog(page).getByLabel("接线触发", { exact: true }).check();
            await expect(dialog(page)).toContainText("接线触发运行过一次以后才量得到");
            await dialog(page).getByLabel("top 输入点").fill("Line1");
            await expect(dialog(page).getByLabel("corner_2 输入点")).toHaveValue("Line1");
            await dialog(page).getByLabel("back 输入点").fill("线1");
            await expect(saveButton(page)).toBeInViewport({ ratio: 1 });
            for (const name of names) {
                const line = dialog(page).getByLabel(`${name} 输入点`);
                await expect(line).toBeInViewport({ ratio: 1 });
                const wrong = name === "back" ? "true" : "false";
                await expect(line).toHaveAttribute("aria-invalid", wrong);
            }
            const file = `capture-8-${viewport.width}x${viewport.height}.png`;
            await page.screenshot({ path: testInfo.outputPath(file) });
            await dialog(page).getByLabel("定时拍照", { exact: true }).check();
            await dialog(page).getByLabel("拍照间隔（毫秒）").fill("0");
            await expect(dialog(page)).toContainText("写 1～3600000 的整数");
            await expect(saveButton(page)).toBeDisabled();
            await page.screenshot({ path: testInfo.outputPath(`timer-${file}`) });
        } finally {
            await fake.dispose();
        }
    });
}
