// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 给工位选相机（任务 038、043）：流程页上列出找到的相机，选一台存进工位文件；直连和厂商驱动两种方式怎么换；打不开的
// 写明原因；没找到、查找出错、运行中、别人先改了怎么说。最后一个用真的 oi_station：换一台相机接着出图。

import { readFileSync } from "node:fs";
import path from "node:path";
import { expect, type Page, test } from "@playwright/test";
import type { CameraDevice, Role } from "../../src/api/types";
import { FakeStation, flowFile } from "./fakeStation";
import { login, watchPolicyViolations } from "./pages";
import { ENGINEER, GRAY_STATION, TestStation } from "./station";

const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [],
};

const BASLER: CameraDevice = {
    id: "Basler-acA2440-20gm-24012345",
    vendor: "Basler",
    model: "acA2440-20gm",
    serial: "24012345",
    transport: "gige",
    address: "192.168.1.20",
    problem: null,
};
const HIKROBOT: CameraDevice = {
    id: "Hikrobot-MV-CS050-10UC-00D12345678",
    vendor: "Hikrobot",
    model: "MV-CS050-10UC",
    serial: "00D12345678",
    transport: "usb3",
    address: "",
    problem: null,
};

// 要采集卡的相机，只有厂商驱动找得到。
const COAXPRESS: CameraDevice = {
    id: "Acme-CXP-25M-A1002003",
    vendor: "Acme",
    model: "CXP-25M",
    serial: "A1002003",
    transport: "cxp",
    address: "",
    problem: null,
};

const list = (features: Record<string, string>) =>
    Object.entries(features).map(([name, value]) => ({ name, value }));

async function openFlow(page: Page, fake: FakeStation, role: Role | null = "engineer") {
    for (const s of fake.run.stations) fake.flows.set(s.id, flowFile(s.id, FLOW));
    if (role !== null) {
        fake.tokens.set("tok", { user: "li", role });
        await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok"));
    }
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
}

const cameraButton = (page: Page) => page.getByTestId("camera-pick");
const dialog = (page: Page) => page.getByRole("dialog");
const saveButton = (page: Page) => dialog(page).getByRole("button", { name: "保存" });
const searched = (page: Page) => page.getByTestId("camera-search");

// 工位文件里第 n 个工位的相机。
function camera(content: unknown, n = 0): Record<string, unknown> {
    const file = content as { stations: { cameras: Record<string, unknown>[] }[] };
    return file.stations[n]!.cameras[0]!;
}

test("从模拟相机换成 USB3 相机：参数去掉，拍照方式留着，存完解锁", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.run.state = "stopped";
        fake.cameraExtras.set("top", {
            id: "Fake_1",
            features: list({ Width: "640", TriggerMode: "Off" }),
        });
        fake.cameraDrivers[0]!.cameras = [BASLER, HIKROBOT];
        let release = () => {};
        fake.cameraGate = new Promise((resolve) => (release = resolve));
        await openFlow(page, fake);
        await expect(cameraButton(page)).toHaveText("相机：Fake_1");
        await cameraButton(page).click();
        await expect(searched(page)).toHaveText("正在查找接着的相机…");
        await expect(saveButton(page)).toBeDisabled();
        release();
        await expect(searched(page)).toHaveText("找到 2 台相机");
        await expect(dialog(page).getByLabel("Fake_1")).toBeChecked();
        await expect(dialog(page)).toContainText("这是模拟相机");
        await expect(dialog(page)).toContainText("IP 192.168.1.20，序列号 24012345");
        await expect(saveButton(page)).toBeDisabled(); // 没换

        await dialog(page).getByLabel("Hikrobot MV-CS050-10UC").check();
        const drop = dialog(page).getByRole("checkbox");
        await expect(drop).toHaveAccessibleName("去掉写给原来那台相机的参数：Width");
        await expect(drop).toBeChecked();
        await saveButton(page).click();
        await expect(dialog(page)).toHaveCount(0);
        await expect(cameraButton(page)).toHaveText(`相机：${HIKROBOT.id}`);
        expect(fake.stationFileSaves).toHaveLength(1);
        expect(fake.stationFileSaves[0]!.ifMatch).toBe("fedcba9876543210");
        expect(camera(fake.stationFileSaves[0]!.content)).toEqual({
            driver: "acquire.aravis",
            id: HIKROBOT.id,
            features: list({ TriggerMode: "Off" }),
        });
        await expect.poll(() => fake.stationFileLock).toBeNull();
    } finally {
        await fake.dispose();
    }
});

test("真相机换真相机：参数默认留着；工位文件里写的是 IP 也认得出", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.run.state = "stopped";
        const features = list({ ExposureTime: "5000" });
        fake.cameraExtras.set("top", { id: BASLER.address, features });
        fake.cameraDrivers[0]!.cameras = [BASLER, HIKROBOT];
        await openFlow(page, fake);
        await cameraButton(page).click();
        await expect(dialog(page).getByLabel("Basler acA2440-20gm")).toBeChecked();
        await expect(dialog(page).getByRole("radio")).toHaveCount(3); // 两台和“自己写”
        await expect(dialog(page)).toContainText("这个工位在用");
        await dialog(page).getByLabel("Hikrobot MV-CS050-10UC").check();
        await expect(dialog(page).getByRole("checkbox")).not.toBeChecked();
        // 点回原来的那台就是没换。
        await dialog(page).getByLabel("Basler acA2440-20gm").check();
        await expect(dialog(page).getByRole("checkbox")).toHaveCount(0);
        await expect(saveButton(page)).toBeDisabled();
        await dialog(page).getByLabel("Hikrobot MV-CS050-10UC").check();
        await saveButton(page).click();
        await expect(dialog(page)).toHaveCount(0);
        expect(camera(fake.stationFileSaves[0]!.content)).toEqual({
            driver: "acquire.aravis",
            id: HIKROBOT.id,
            features,
        });
    } finally {
        await fake.dispose();
    }
});

test("打不开的相机选不了，写明原因；处理好以后重新查找", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.run.state = "stopped";
        fake.cameraDrivers[0]!.cameras = [
            { ...HIKROBOT, problem: { code: "FailedPrecondition", message: "no WinUSB driver" } },
            { ...BASLER, problem: { code: "Unavailable", message: "in use" } },
        ];
        await openFlow(page, fake);
        await cameraButton(page).click();
        const usb = dialog(page).getByLabel("Hikrobot MV-CS050-10UC");
        await expect(usb).toBeDisabled();
        await expect(usb).toHaveAccessibleDescription(/安装指南第 10 节换成 WinUSB 驱动/);
        const gige = dialog(page).getByLabel("Basler acA2440-20gm");
        await expect(gige).toBeDisabled();
        await expect(gige).toHaveAccessibleDescription(/被别的程序占着/);

        fake.cameraDrivers[0]!.cameras = [HIKROBOT, BASLER];
        await dialog(page).getByRole("button", { name: "重新查找" }).click();
        await expect(usb).toBeEnabled();
        expect(fake.cameraSearches).toBe(2);
    } finally {
        await fake.dispose();
    }
});

test("厂商驱动找到的相机：同一台能在直连和厂商驱动之间换，参数留着", async ({ page }) => {
    const fake = await FakeStation.start(["top", "side"]);
    try {
        fake.run.state = "stopped";
        const features = list({ ExposureTime: "5000" });
        fake.cameraExtras.set("top", {
            id: BASLER.address,
            features,
            options: { "aravis.x": "1" },
        });
        fake.cameraExtras.set("side", { id: "Fake_1" });
        const noDriver = { code: "FailedPrecondition" as const, message: "no WinUSB driver" };
        fake.cameraDrivers[0]!.cameras = [BASLER, { ...HIKROBOT, problem: noDriver }];
        const viaVendor = { ...BASLER, address: "" };
        fake.cameraDrivers.push({
            name: "acquire.gentl",
            available: true,
            error: null,
            cameras: [viaVendor, HIKROBOT, COAXPRESS],
        });
        await openFlow(page, fake);
        await cameraButton(page).click();
        await expect(searched(page)).toHaveText("找到 3 台相机");
        await expect(page.getByTestId("camera-search-error")).toHaveCount(0);
        await expect(dialog(page).getByLabel("Acme CXP-25M")).toBeEnabled();
        await expect(dialog(page)).toContainText("CoaXPress，厂商驱动");
        // 没换 WinUSB 的 USB3 相机，直连打不开，厂商驱动能用
        await expect(dialog(page).getByLabel(/Hikrobot.*USB3$/)).toBeDisabled();
        await expect(dialog(page).getByLabel(/Hikrobot.*USB3，厂商驱动/)).toBeEnabled();

        const direct = dialog(page).getByLabel(/Basler.*网口$/);
        const vendor = dialog(page).getByLabel(/Basler.*网口，厂商驱动/);
        await expect(direct).toBeChecked();
        await expect(vendor).toHaveAccessibleDescription(
            /就是这个工位在用的那台，选这行改成用厂商驱动/,
        );
        await vendor.check();
        await expect(dialog(page).getByRole("checkbox")).toHaveCount(0); // 还是那台，不问参数
        await saveButton(page).click();
        await expect(cameraButton(page)).toHaveText(`相机：${BASLER.id}`);
        expect(camera(fake.stationFileSaves[0]!.content)).toEqual({
            driver: "acquire.gentl",
            id: BASLER.id,
            features,
        });
        await cameraButton(page).click();
        await expect(vendor).toBeChecked();
        await expect(direct).toHaveAccessibleDescription(/选这行改成直连/);

        // 别的工位用着的，换一种方式也算同一台
        await dialog(page).getByRole("button", { name: "取消" }).click();
        await page.getByLabel("工位").selectOption("side");
        await cameraButton(page).click();
        await expect(direct).toHaveAccessibleDescription(/工位 top 在用/);
        await direct.check();
        await expect(page.getByTestId("camera-swap")).toContainText("工位 top 改用 Fake_1");
    } finally {
        await fake.dispose();
    }
});

test("厂商驱动：没装不算出错；有一家出错时别的照样列；连不上、正在用的说得清楚", async ({
    page,
}) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.run.state = "stopped";
        fake.cameraExtras.set("top", { id: BASLER.id });
        const gentl = {
            name: "acquire.gentl",
            available: false,
            error: null as { code: "Internal"; message: string } | null,
            cameras: [] as CameraDevice[],
        };
        fake.cameraDrivers.push(gentl);
        await openFlow(page, fake);
        await cameraButton(page).click();
        await expect(page.getByTestId("camera-none")).toContainText("先装厂商的软件");
        const problem = page.getByTestId("camera-search-error");
        await expect(problem).toHaveCount(0);

        const again = dialog(page).getByRole("button", { name: "重新查找" });
        gentl.available = true;
        gentl.error = { code: "Internal", message: "old.cti: cannot initialize the driver" };
        gentl.cameras = [
            { ...COAXPRESS, problem: { code: "FailedPrecondition", message: "no access" } },
        ];
        await again.click();
        await expect(problem).toHaveText(
            "有的厂商驱动出错，它的相机可能没列出来：old.cti: cannot initialize the driver",
        );
        const other = dialog(page).getByLabel("Acme CXP-25M");
        await expect(other).toBeDisabled();
        await expect(other).toHaveAccessibleDescription(/厂商驱动连不上它/);

        // 运行中：直连占着，厂商驱动说它被占用
        fake.setRunState("running");
        gentl.error = null;
        gentl.cameras = [{ ...BASLER, problem: { code: "Unavailable", message: "in use" } }];
        await again.click();
        await expect(dialog(page).getByLabel(/Basler.*厂商驱动/)).toHaveAccessibleDescription(
            /OpenInspect 正在用它取图。先停止运行/,
        );
    } finally {
        await fake.dispose();
    }
});

test("选别的工位的相机：说清楚会对调，两个工位一起改", async ({ page }) => {
    const fake = await FakeStation.start(["top", "side"]);
    try {
        fake.run.state = "stopped";
        fake.cameraExtras.set("top", { id: BASLER.id });
        fake.cameraExtras.set("side", { id: HIKROBOT.id });
        fake.cameraDrivers[0]!.cameras = [BASLER, HIKROBOT];
        await openFlow(page, fake);
        await cameraButton(page).click();
        const other = dialog(page).getByLabel("Hikrobot MV-CS050-10UC");
        await expect(other).toHaveAccessibleDescription(/工位 side 在用/);
        await other.check();
        await expect(page.getByTestId("camera-swap")).toContainText("工位 side 改用");
        await saveButton(page).click();
        await expect(cameraButton(page)).toHaveText(`相机：${HIKROBOT.id}`);
        const saved = fake.stationFileSaves[0]!.content;
        expect(camera(saved, 0)).toMatchObject({ id: HIKROBOT.id });
        expect(camera(saved, 1)).toMatchObject({ id: BASLER.id });
        await page.getByLabel("工位").selectOption("side");
        await expect(cameraButton(page)).toHaveText(`相机：${BASLER.id}`);
    } finally {
        await fake.dispose();
    }
});

test("一台也没找到、查找出错、没装驱动都说得清楚；可以自己写 IP", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.run.state = "stopped";
        await openFlow(page, fake);
        await cameraButton(page).click();
        await expect(searched(page)).toHaveText("找到 0 台相机");
        await expect(page.getByTestId("camera-none")).toBeVisible();
        await expect(dialog(page).getByLabel("top")).toHaveAccessibleDescription(/现在没找到/);

        const again = dialog(page).getByRole("button", { name: "重新查找" });
        const problem = page.getByTestId("camera-search-error");
        fake.cameraDrivers[0]!.error = { code: "Internal", message: "no network" };
        await again.click();
        await expect(problem).toHaveText("相机驱动 acquire.aravis 查找出错：no network");
        fake.cameraDrivers = [];
        await again.click();
        await expect(problem).toContainText("没有相机驱动：重新运行安装程序");

        await dialog(page).getByLabel("自己写").check();
        await expect(saveButton(page)).toBeDisabled();
        await dialog(page).getByLabel("相机的 IP 或编号").fill(" 192.168.1.30 ");
        await saveButton(page).click();
        await expect(cameraButton(page)).toHaveText("相机：192.168.1.30");
        expect(camera(fake.stationFileSaves[0]!.content)).toEqual({
            driver: "acquire.aravis",
            id: "192.168.1.30",
        });
    } finally {
        await fake.dispose();
    }
});

test("运行中不能存；别人锁着说得清楚；没登录的只看得到是哪一台", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.cameraDrivers[0]!.cameras = [HIKROBOT];
        await openFlow(page, fake, null);
        await expect(cameraButton(page)).toHaveText("相机：top");
        await expect(page.locator("button[data-testid=camera-pick]")).toHaveCount(0);
        fake.users.set("li", { password: "li-pass", role: "engineer" });
        await page.getByRole("button", { name: "登录" }).click();
        await login(page, "li", "li-pass");
        await fake.accept(); // 登录以后重新连

        await cameraButton(page).click();
        await dialog(page).getByLabel("Hikrobot MV-CS050-10UC").check();
        await expect(page.getByTestId("camera-running")).toHaveText("正在运行，先停止再改。");
        await expect(saveButton(page)).toBeDisabled();
        fake.setRunState("stopped");
        fake.lockStationFileAsOther("wang");
        await saveButton(page).click();
        await expect(dialog(page).getByRole("alert")).toHaveText(
            "没存上：wang正在改工位文件，等改完再存。",
        );
        expect(fake.stationFileSaves).toEqual([]);
        expect(fake.stationFileLock?.lock.user).toBe("wang"); // 没去解别人的锁
        fake.stationFileLock = null;
        await saveButton(page).click();
        await expect(cameraButton(page)).toHaveText(`相机：${HIKROBOT.id}`);

        // 正在改流程时先不让换。
        await page.getByRole("button", { name: "编辑", exact: true }).click();
        await expect(cameraButton(page)).toBeDisabled();
    } finally {
        await fake.dispose();
    }
});

for (const viewport of [
    { width: 1366, height: 768 },
    { width: 1920, height: 1080 },
]) {
    test(`截图：选相机 ${viewport.width}×${viewport.height}`, async ({ page }, testInfo) => {
        const fake = await FakeStation.start(["top", "side"]);
        try {
            fake.run.state = "stopped";
            fake.cameraExtras.set("top", {
                id: "Fake_1",
                features: list({ Width: "640", Height: "480", AcquisitionFramePeriod: "500000" }),
            });
            fake.cameraExtras.set("side", { id: BASLER.id });
            const more = [2, 3, 4].map((n) => ({
                ...BASLER,
                id: `Basler-acA2440-20gm-2401234${n}`,
                serial: `2401234${n}`,
                address: `192.168.1.2${n}`,
            }));
            fake.cameraDrivers[0]!.cameras = [
                BASLER,
                HIKROBOT,
                {
                    ...HIKROBOT,
                    id: "Daheng-MER2-503-36U3M-FCS22010001",
                    vendor: "Daheng Imaging",
                    model: "MER2-503-36U3M",
                    serial: "FCS22010001",
                    problem: { code: "FailedPrecondition", message: "no WinUSB driver" },
                },
                ...more,
            ];
            fake.cameraDrivers.push({
                name: "acquire.gentl",
                available: true,
                error: null,
                cameras: [{ ...BASLER, address: "" }, HIKROBOT, COAXPRESS],
            });
            await page.setViewportSize(viewport);
            await openFlow(page, fake);
            await expect(cameraButton(page)).toBeInViewport({ ratio: 1 });
            await cameraButton(page).click();
            await dialog(page)
                .getByLabel(/Hikrobot.*USB3$/)
                .check();
            await expect(saveButton(page)).toBeInViewport({ ratio: 1 });
            // 小屏幕上放不下的相机在列表里滚动，不能盖到下面的字上。
            const below = dialog(page).getByText("IP 192.168.1.22");
            if (viewport.height < 800) await expect(below).not.toBeInViewport();
            const name = `camera-${viewport.width}x${viewport.height}`;
            await page.screenshot({ path: testInfo.outputPath(`${name}-dialog.png`) });
            await dialog(page)
                .getByLabel(/Hikrobot.*厂商驱动/)
                .check();
            await dialog(page)
                .getByLabel(/CXP-25M/)
                .scrollIntoViewIfNeeded();
            await page.screenshot({ path: testInfo.outputPath(`${name}-vendor.png`) });
            await saveButton(page).click();
            await expect(dialog(page)).toHaveCount(0);
            await expect(cameraButton(page)).toBeInViewport({ ratio: 1 });
            await page.screenshot({ path: testInfo.outputPath(`${name}-flow.png`) });
        } finally {
            await fake.dispose();
        }
    });
}

test("真服务：换一台相机，开始运行用的是新的那台", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    const server = await TestStation.start([GRAY_STATION]);
    try {
        await page.goto(server.url());
        await page.getByRole("button", { name: "登录" }).click();
        await login(page, ENGINEER.name, ENGINEER.password);
        await page.getByRole("button", { name: "流程", exact: true }).click();
        await expect(cameraButton(page)).toHaveText("相机：pattern-1");
        await cameraButton(page).click();
        await expect(searched(page)).toHaveText("找到 4 台相机");
        const cameras = dialog(page).getByLabel("OpenInspect TestPattern");
        await expect(cameras.nth(0)).toBeChecked();
        await expect(cameras.nth(1)).toHaveAccessibleDescription("序列号 2");
        await cameras.nth(1).check();
        await saveButton(page).click();
        await expect(cameraButton(page)).toHaveText("相机：pattern-2");
        const file: unknown = JSON.parse(
            readFileSync(path.join(server.dir, "station.json"), "utf8"),
        );
        expect(camera(file)).toMatchObject({ driver: "acquire.test_pattern", id: "pattern-2" });

        await page.getByRole("button", { name: "运行", exact: true }).click();
        await page.getByRole("button", { name: "开始运行" }).click();
        await expect(page.getByTestId("run-state")).toHaveText("运行中");
        await expect(page.getByTestId("total")).not.toHaveText("0");
        expect(violations).toEqual([]);
    } finally {
        await server.dispose();
    }
});

test("添加别的工位的相机，确认后移除工位并统一为定时拍照", async ({ page }) => {
    const fake = await FakeStation.start(["top", "side"]);
    try {
        fake.run.state = "stopped";
        fake.cameraExtras.set("top", { id: BASLER.id, features: list({ TriggerMode: "Off" }) });
        fake.cameraExtras.set("side", { id: HIKROBOT.id });
        fake.cameraDrivers[0]!.cameras = [BASLER, HIKROBOT];
        await openFlow(page, fake);
        await cameraButton(page).click();
        await dialog(page).getByText("添加相机").click();
        await dialog(page).getByLabel("相机名", { exact: true }).fill("side");
        await dialog(page).getByLabel("Hikrobot MV-CS050-10UC").check();
        await expect(dialog(page)).toContainText("每 1000 毫秒");
        await expect(saveButton(page)).toBeDisabled();
        await dialog(page)
            .getByLabel(/确认从工位文件中移除整个工位 side/)
            .check();
        await saveButton(page).click();
        await expect(cameraButton(page)).toHaveText("相机：2 台");
        expect(fake.stationFileContent()).toMatchObject({
            version: 2,
            stations: [
                {
                    id: "top",
                    cameras: [
                        { id: BASLER.id, software_trigger_interval_ms: 1000 },
                        { input: "side", id: HIKROBOT.id, software_trigger_interval_ms: 1000 },
                    ],
                },
            ],
        });
        expect(fake.flows.has("side")).toBe(true);
    } finally {
        await fake.dispose();
    }
});

// 工位 top 有几台相机，名字和编号由 cameras 给。
function useCameras(fake: FakeStation, cameras: Record<string, string>) {
    fake.setMulti(Object.keys(cameras));
    fake.stationFile = {
        revision: "fedcba9876543210",
        content: {
            format: "openinspect.station",
            version: 2,
            name: "一号线",
            stations: [
                {
                    id: "top",
                    flow: "flows/top.json",
                    cameras: Object.entries(cameras).map(([input, id]) => ({
                        input,
                        driver: "acquire.aravis",
                        id,
                        trigger: "command",
                    })),
                },
            ],
        },
    };
}

const cameraTab = (page: Page, name: string) =>
    dialog(page)
        .getByRole("group", { name: "工位相机" })
        .getByRole("button", { name, exact: true });

test("几台相机：标出这个工位别的相机在用哪台，不能选；没保存就点另一台先问一句", async ({
    page,
}) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.run.state = "stopped";
        useCameras(fake, { top: BASLER.address, side: HIKROBOT.id });
        const spare = {
            ...BASLER,
            id: "Basler-acA2440-20gm-24012399",
            model: "spare",
            serial: "24012399",
            address: "192.168.1.29",
        };
        fake.cameraDrivers[0]!.cameras = [BASLER, HIKROBOT, spare];
        await openFlow(page, fake);
        await cameraButton(page).click();
        await expect(cameraTab(page, "主 · top")).toHaveAttribute("aria-pressed", "true");
        await expect(page.getByTestId("camera-id")).toHaveText(`top 是 ${BASLER.address}`);
        const other = dialog(page).getByLabel("Hikrobot MV-CS050-10UC");
        await expect(other).toBeDisabled();
        await expect(other).toHaveAccessibleDescription(/这个工位的 side 在用/);

        // 自己写编号也认得出来。
        await dialog(page).getByLabel("自己写").check();
        await dialog(page).getByLabel("相机的 IP 或编号").fill(HIKROBOT.id);
        await expect(dialog(page)).toContainText("这个工位的 side 已经在用这台相机");
        await expect(saveButton(page)).toBeDisabled();

        await cameraTab(page, "side").click();
        await expect(dialog(page).getByRole("alert")).toContainText("top 还没保存");
        await expect(cameraTab(page, "主 · top")).toHaveAttribute("aria-pressed", "true");
        await dialog(page).getByRole("button", { name: "放弃改动" }).click();
        await expect(cameraTab(page, "side")).toHaveAttribute("aria-pressed", "true");
        await expect(dialog(page).getByRole("alert")).toHaveCount(0);
        await expect(other).toBeChecked();
        await expect(dialog(page).getByLabel("Basler acA2440-20gm")).toBeDisabled(); // 写的是 IP

        await dialog(page).getByLabel("Basler spare").check();
        await dialog(page).getByLabel("设为主相机").check();
        await saveButton(page).click();
        await expect(dialog(page)).toHaveCount(0);
        expect(fake.stationFileContent()).toMatchObject({
            version: 2,
            stations: [
                {
                    cameras: [
                        { input: "side", id: spare.id, trigger: "command" },
                        { input: "top", id: BASLER.address, trigger: "command" },
                    ],
                },
            ],
        });
    } finally {
        await fake.dispose();
    }
});

test("添加相机：名字没写时只说明规则，写错了才变红", async ({ page }) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.run.state = "stopped";
        useCameras(fake, { top: BASLER.id, side: HIKROBOT.id });
        await openFlow(page, fake);
        await cameraButton(page).click();
        await cameraTab(page, "添加相机").click();
        const name = dialog(page).getByLabel("相机名", { exact: true });
        const wrong = dialog(page).locator(".error");
        await expect(name).toHaveValue("");
        await expect(name).toHaveAttribute("aria-invalid", "false");
        await expect(dialog(page)).toContainText("只能用字母、数字和下划线");
        await expect(wrong).toHaveCount(0);

        await dialog(page).getByLabel("自己写").check();
        await dialog(page).getByLabel("相机的 IP 或编号").fill("192.168.1.30");
        await expect(saveButton(page)).toBeDisabled();
        await name.fill("Side");
        await expect(name).toHaveAttribute("aria-invalid", "true");
        await expect(wrong).toHaveText("相机名重复，大小写不同也算同名。");
        await name.fill("3号");
        await expect(wrong).toContainText("相机名只能用字母、数字和下划线");
        await expect(saveButton(page)).toBeDisabled();
        await name.fill("back");
        await expect(wrong).toHaveCount(0);
        await saveButton(page).click();
        await expect(cameraButton(page)).toHaveText("相机：3 台");
    } finally {
        await fake.dispose();
    }
});

for (const viewport of [
    { width: 1366, height: 768 },
    { width: 1920, height: 1080 },
]) {
    test(`截图：8 台相机不用滚动 ${viewport.width}×${viewport.height}`, async ({
        page,
    }, testInfo) => {
        const fake = await FakeStation.start(["top"]);
        try {
            fake.run.state = "stopped";
            const names = ["top", "side_left", "side_right", "front_upper_label", "back"];
            names.push("bottom", "corner_1", "corner_2");
            const devices = names.map((_, i) => ({
                ...BASLER,
                id: `Basler-acA2440-20gm-2401234${i}`,
                serial: `2401234${i}`,
                address: `192.168.1.2${i}`,
            }));
            useCameras(fake, Object.fromEntries(names.map((name, i) => [name, devices[i]!.id])));
            fake.cameraDrivers[0]!.cameras = [...devices, HIKROBOT];
            await page.setViewportSize(viewport);
            await openFlow(page, fake);
            await cameraButton(page).click();
            for (const name of names) {
                const label = name === "top" ? "主 · top" : name;
                await expect(cameraTab(page, label)).toBeInViewport({ ratio: 1 });
            }
            const add = cameraTab(page, "添加相机");
            await expect(add).toBeInViewport({ ratio: 1 });
            await expect(add).toBeDisabled(); // 最多 8 台
            await cameraTab(page, "side_right").click();
            await dialog(page).getByLabel("Hikrobot MV-CS050-10UC").check();
            await cameraTab(page, "back").click(); // 多一行“还没保存”也放得下
            await expect(saveButton(page)).toBeInViewport({ ratio: 1 });
            const file = `camera-8-${viewport.width}x${viewport.height}.png`;
            await page.screenshot({ path: testInfo.outputPath(file) });
        } finally {
            await fake.dispose();
        }
    });
}
