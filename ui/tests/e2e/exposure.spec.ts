// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 在流程页看着画面调相机曝光（任务 042）：拖滑块、填数，画面跟着变；存进工位文件，不存就放开相机；自动曝光、
// 相机不收、断开、被放开、正在运行、几台相机的工位怎么说。最后一个用真的 oi_station 和测试相机。

import { readFileSync } from "node:fs";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import type { Role } from "../../src/api/types";
import { FakeStation, flowFile } from "./fakeStation";
import { EXPOSURE, GAIN, tuneGone } from "./fakeTune";
import { login, watchPolicyViolations } from "./pages";
import { ENGINEER, GRAY_STATION, TestStation } from "./station";

const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [],
};

async function openFlow(page: Page, fake: FakeStation, role: Role = "engineer") {
    for (const s of fake.run.stations) fake.flows.set(s.id, flowFile(s.id, FLOW));
    fake.tokens.set("tok", { user: "li", role });
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
}

async function withFake(body: (fake: FakeStation) => Promise<void>) {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.run.state = "stopped";
        await body(fake);
    } finally {
        await fake.dispose();
    }
}

const openButton = (page: Page) => page.getByRole("button", { name: "调曝光" });
const dialog = (page: Page) => page.getByRole("dialog");
const button = (page: Page, name: string) => dialog(page).getByRole("button", { name });
const exposure = (page: Page) => dialog(page).getByRole("textbox", { name: "曝光时间" });
const gain = (page: Page) => dialog(page).getByRole("textbox", { name: "增益" });
const slider = (page: Page, name = "曝光时间") =>
    dialog(page).getByRole("slider", { name: `${name}的滑块` });
const brightness = (page: Page) => dialog(page).getByTestId("tune-brightness");

interface Camera {
    features?: { name: string; value: string }[];
}
function features(content: unknown, n = 0): [string, string][] {
    const file = content as { stations: { cameras: Camera[] }[] };
    return (file.stations[0]!.cameras[n]!.features ?? []).map((f) => [f.name, f.value]);
}

test("拖滑块、填数，画面跟着变；保存写进工位文件，相机放开", async ({ page }) => {
    await withFake(async (fake) => {
        fake.cameraExtras.set("top", { features: [{ name: "TriggerMode", value: "Off" }] });
        await openFlow(page, fake);
        await openButton(page).click();
        await expect(exposure(page)).toHaveValue("5000");
        await expect(dialog(page).getByText("= 5 毫秒")).toBeVisible();
        await expect(brightness(page)).toHaveText("平均亮度 50%，过曝 0.0%");
        await expect(button(page, "保存")).toBeDisabled();

        await exposure(page).fill("10000");
        await exposure(page).press("Enter");
        await expect(brightness(page)).toContainText("平均亮度 8");
        await expect(brightness(page)).not.toContainText("过曝 0.0%");
        await expect(dialog(page)).toBeVisible(); // 回车不是保存

        await slider(page).focus();
        await page.keyboard.press("ArrowLeft");
        await expect(exposure(page)).not.toHaveValue("10000");
        const chosen = await exposure(page).inputValue();
        expect(Number(chosen)).toBeLessThan(10_000);
        expect(Number(chosen)).toBeGreaterThan(9000);

        // 填完直接点保存：等相机收下再存。
        await gain(page).fill("6.5");
        await button(page, "保存").click();
        await expect(dialog(page)).toHaveCount(0);
        expect(features(fake.stationFileSaves.at(-1)?.content)).toEqual([
            ["TriggerMode", "Off"],
            ["ExposureAuto", "Off"],
            ["ExposureTime", chosen],
            ["GainAuto", "Off"],
            ["Gain", "6.5"],
        ]);
        expect(fake.stationFileLock).toBeNull();
        await expect.poll(() => fake.tune.opened).toBeNull();
        expect(fake.tune.log[0]).toBe("open");
        expect(fake.tune.log.at(-1)).toBe("close");
    });
});

test("不保存就关掉：放开相机，工位文件不动；曝光很长时也不用等", async ({ page }) => {
    await withFake(async (fake) => {
        await openFlow(page, fake);
        await openButton(page).click();
        await expect(brightness(page)).toContainText("平均亮度");
        await slider(page, "增益").press("End");
        await expect(gain(page)).toHaveValue("24");
        await expect.poll(() => fake.tune.log).toContain('set {"gain":24}');
        let release = () => {};
        fake.tune.shotGate = new Promise((resolve) => (release = resolve));
        await page.waitForTimeout(300); // 正在等一张很久才来的图
        await page.keyboard.press("Escape");
        await expect(dialog(page)).toHaveCount(0);
        await expect.poll(() => fake.tune.opened).toBeNull();
        release();
        expect(fake.stationFileSaves).toEqual([]);
    });
});

test("填的数不对：说明原因，不发给相机，不能保存", async ({ page }) => {
    await withFake(async (fake) => {
        await openFlow(page, fake);
        await openButton(page).click();
        await exposure(page).fill("5");
        await exposure(page).press("Enter");
        await expect(dialog(page).getByText("最小 20")).toBeVisible();
        await expect(button(page, "保存")).toBeDisabled();
        await exposure(page).fill("2000000");
        await exposure(page).press("Enter");
        await expect(dialog(page).getByText("最小 20")).toHaveCount(0);
        await expect(dialog(page).getByText("= 2 秒")).toBeVisible();
        await expect(dialog(page).getByText("运行时可能等不到图")).toContainText("1000 毫秒");
        await expect(button(page, "保存")).toBeEnabled();
        await expect.poll(() => fake.tune.log).toEqual(["open", 'set {"exposure":2000000}']);
    });
});

test("相机凑到自己的一格：显示、存的都是它真正用的值", async ({ page }) => {
    await withFake(async (fake) => {
        fake.tune.cameras.set("image", {
            exposure: { ...EXPOSURE, step: 35, value: 4900, auto_feature: null, auto: null },
            gain: null,
        });
        await openFlow(page, fake);
        await openButton(page).click();
        await expect(dialog(page).getByText("这台相机不能在这里调增益。")).toBeVisible();
        await exposure(page).fill("1000");
        await button(page, "保存").click();
        await expect(dialog(page)).toHaveCount(0);
        expect(features(fake.stationFileSaves.at(-1)?.content)).toEqual([["ExposureTime", "1015"]]);
    });
});

test("相机在自动曝光：说明白，可以固定成现在的值", async ({ page }) => {
    await withFake(async (fake) => {
        fake.tune.cameras.set("image", {
            exposure: { ...EXPOSURE, value: 7300, auto: "Continuous" },
            gain: { ...GAIN },
        });
        await openFlow(page, fake);
        await openButton(page).click();
        await expect(dialog(page).getByText("现在是相机自己在调")).toBeVisible();
        const camera = fake.tune.cameras.get("image")!;
        camera.exposure!.value = 8800; // 相机自己改了
        await expect(exposure(page)).toHaveValue("8800");
        await button(page, "固定成现在的值").click();
        await expect(dialog(page).getByText("现在是相机自己在调")).toHaveCount(0);
        await button(page, "保存").click();
        await expect(dialog(page)).toHaveCount(0);
        expect(features(fake.stationFileSaves.at(-1)?.content)).toEqual([
            ["ExposureAuto", "Off"],
            ["ExposureTime", "8800"],
        ]);
    });
});

test("相机不收这个值：说明原因，改回来，接着拍", async ({ page }) => {
    await withFake(async (fake) => {
        await openFlow(page, fake);
        await openButton(page).click();
        await expect(exposure(page)).toHaveValue("5000");
        fake.tune.setReplies.push({
            status: 409,
            body: { error: { code: "FailedPrecondition", reason: "", message: "not writable" } },
        });
        await exposure(page).fill("9000");
        await button(page, "保存").click();
        await expect(dialog(page).getByRole("alert")).toHaveText(
            "相机不收这个值。（not writable）",
        );
        await expect(exposure(page)).toHaveValue("5000");
        await expect(button(page, "保存")).toBeDisabled();
        expect(fake.stationFileSaves).toEqual([]);
        const { shots } = fake.tune;
        await expect.poll(() => fake.tune.shots).toBeGreaterThan(shots);
    });
});

test("相机打不开、断开、被放开：说明原因，重新打开后改过的还在", async ({ page }) => {
    await withFake(async (fake) => {
        fake.tune.openReplies.push({
            status: 409,
            body: {
                error: {
                    code: "FailedPrecondition",
                    reason: "busy",
                    message: "'zhang' is tuning the camera of station 'top'",
                },
            },
        });
        await openFlow(page, fake);
        await openButton(page).click();
        const alert = dialog(page).getByRole("alert");
        await expect(alert).toContainText("别人正在调相机");
        await expect(alert).toContainText("zhang");
        await button(page, "重新打开").click();
        await exposure(page).fill("9000");
        await exposure(page).press("Enter");
        await expect.poll(() => fake.tune.log).toContain('set {"exposure":9000}');

        fake.tune.shotReplies.push({
            status: 503,
            body: { error: { code: "Unavailable", reason: "camera_lost", message: "gone" } },
        });
        await expect(alert).toHaveText("相机断开了，看看电源和线。（gone）");
        await button(page, "重新打开").click();
        await expect(exposure(page)).toHaveValue("9000");

        fake.tune.shotReplies.push(tuneGone());
        await expect(alert).toContainText("相机已经放开了");
        // 相机不在也能存已经调好的。
        await button(page, "保存").click();
        await expect(dialog(page)).toHaveCount(0);
        expect(features(fake.stationFileSaves.at(-1)?.content)).toEqual([
            ["ExposureAuto", "Off"],
            ["ExposureTime", "9000"],
        ]);
    });
});

test("等不到图：接着拍，来了图就不再说", async ({ page }) => {
    await withFake(async (fake) => {
        const noImage = {
            status: 504,
            body: { error: { code: "DeadlineExceeded", reason: "no_image", message: "slow" } },
        };
        await openFlow(page, fake);
        fake.tune.shotReplies.push(...Array<typeof noImage>(8).fill(noImage));
        await openButton(page).click();
        const notice = dialog(page).getByText("等了很久没有图");
        await expect(notice).toBeVisible();
        await expect(brightness(page)).toContainText("平均亮度");
        await expect(notice).toHaveCount(0);
    });
});

test("正在运行时不能调；停了自己打开，又开始运行就放开", async ({ page }) => {
    await withFake(async (fake) => {
        fake.run.state = "running";
        await openFlow(page, fake);
        await openButton(page).click();
        await expect(page.getByTestId("tune-running")).toHaveText("正在运行，先停止再调。");
        expect(fake.tune.log).toEqual([]);
        fake.setRunState("stopped");
        await expect(exposure(page)).toHaveValue("5000");
        fake.setRunState("starting");
        await expect(page.getByTestId("tune-running")).toBeVisible();
        await expect(exposure(page)).toHaveCount(0);
        await expect.poll(() => fake.tune.opened).toBeNull();
    });
});

test("几台相机的工位：先选哪一台，各改各的，一起存", async ({ page }) => {
    await withFake(async (fake) => {
        const camera = (input: string) => ({ input, driver: "acquire.aravis", id: `cam-${input}` });
        fake.stationFile = {
            revision: "1111111111111111",
            content: {
                format: "openinspect.station",
                version: 2,
                stations: [
                    {
                        id: "top",
                        flow: "flows/top.json",
                        cameras: [camera("front"), camera("back")],
                    },
                ],
            },
        };
        for (const [input, value] of [
            ["front", 1000],
            ["back", 2000],
        ] as const) {
            fake.tune.cameras.set(input, { exposure: { ...EXPOSURE, value }, gain: { ...GAIN } });
        }
        await openFlow(page, fake);
        await openButton(page).click();
        await expect(exposure(page)).toHaveValue("1000");
        await exposure(page).fill("1500"); // 填完马上换相机，填的也要用上
        await dialog(page).getByRole("combobox").focus(); // selectOption 自己不会让格子失去焦点
        await dialog(page).getByRole("combobox").selectOption("back");
        await expect(exposure(page)).toHaveValue("2000");
        await exposure(page).fill("2500");
        await button(page, "保存").click();
        await expect(dialog(page)).toHaveCount(0);
        const saved = fake.stationFileSaves.at(-1)?.content;
        expect(features(saved, 0)).toContainEqual(["ExposureTime", "1500"]);
        expect(features(saved, 1)).toContainEqual(["ExposureTime", "2500"]);
        // 先放开前一台再打开后一台。
        expect(fake.tune.log.indexOf("close")).toBeLessThan(fake.tune.log.indexOf("open back"));
    });
});

test("只能看的账号没有“调曝光”；改流程时不能点", async ({ page }) => {
    await withFake(async (fake) => {
        await openFlow(page, fake, "viewer");
        await expect(page.getByTestId("camera-pick")).toBeVisible();
        await expect(openButton(page)).toHaveCount(0);
        fake.tokens.set("tok", { user: "li", role: "engineer" });
        await page.reload();
        await fake.accept();
        await page.getByRole("button", { name: "流程", exact: true }).click();
        await page.getByRole("button", { name: "编辑" }).click();
        await expect(openButton(page)).toBeDisabled();
    });
});

for (const viewport of [
    { width: 1366, height: 768 },
    { width: 1920, height: 1080 },
]) {
    test(`${viewport.width}×${viewport.height}：画面和按钮都看得到`, async ({ page }, testInfo) => {
        await withFake(async (fake) => {
            await page.setViewportSize(viewport);
            await openFlow(page, fake);
            await expect(openButton(page)).toBeInViewport({ ratio: 1 });
            await openButton(page).click();
            await expect(brightness(page)).toContainText("平均亮度");
            await expect(brightness(page)).toBeInViewport({ ratio: 1 });
            await expect(slider(page, "增益")).toBeInViewport({ ratio: 1 });
            await expect(button(page, "保存")).toBeInViewport({ ratio: 1 });
            const name = `exposure-${viewport.width}x${viewport.height}.png`;
            await page.screenshot({ path: testInfo.outputPath(name) });
        });
    });
}

test("真服务：调亮、保存，工位文件写上，开始运行用的是新曝光", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    const station = {
        ...GRAY_STATION,
        // 亮暗跟着曝光走；存的曝光比原来暗一半。
        features: { ...GRAY_STATION.features, SceneLight: "Real", ExposureTime: "2500" },
    };
    const server = await TestStation.start([station]);
    try {
        await page.goto(server.url());
        await page.getByRole("button", { name: "登录" }).click();
        await login(page, ENGINEER.name, ENGINEER.password);
        await page.getByRole("button", { name: "流程", exact: true }).click();
        await openButton(page).click();
        await expect(exposure(page)).toHaveValue("2500");
        const mean = async () =>
            Number(/平均亮度 (\d+)%/.exec((await brightness(page).textContent()) ?? "")?.[1]);
        await expect(brightness(page)).toContainText("平均亮度");
        const dark = await mean();
        await exposure(page).fill("5000");
        await exposure(page).press("Enter");
        await expect.poll(mean).toBeGreaterThan(dark * 1.5);
        await button(page, "保存").click();
        await expect(dialog(page)).toHaveCount(0);
        const file: unknown = JSON.parse(
            readFileSync(path.join(server.dir, "station.json"), "utf8"),
        );
        const saved = features(file);
        const at = saved.findIndex(([name]) => name === "ExposureTime");
        expect(saved.slice(at - 1, at + 1)).toEqual([
            ["ExposureAuto", "Off"],
            ["ExposureTime", "5000"],
        ]);

        // 相机放开了，马上能开始运行。
        await page.getByRole("button", { name: "运行", exact: true }).click();
        await page.getByRole("button", { name: "开始运行" }).click();
        await expect(page.getByTestId("run-state")).toHaveText("运行中");
        await expect(page.getByTestId("total")).not.toHaveText("0");
        expect(violations).toEqual([]);
    } finally {
        await server.dispose();
    }
});
