// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页的显卡加速：装运行库、检查、打开、删除，运行画面上写明用的是显卡还是 CPU。用假服务：真的要有 NVIDIA
// 显卡。截图（1366×768 和 1920×1080）存进测试的输出目录。

import { readFile } from "node:fs/promises";
import { expect, type Page, test } from "@playwright/test";
import type { GpuCheck, ModelInfo } from "../../src/api/types";
import { ACCELERATION, gpuCheck } from "./accelerationSamples";
import { FakeStation } from "./fakeStation";
import { watchPolicyViolations } from "./pages";

const MODEL: ModelInfo = {
    name: "零件A-第3版",
    path: "D:/OpenInspect/一号线/models/零件A-第3版/model.onnx",
    meta: {
        name: "零件A-第3版",
        task: "detect",
        architecture: "rf-detr-nano",
        license: "Apache-2.0",
        input_width: 384,
        input_height: 384,
    },
    problem: null,
    evaluation_only: false,
    suggested_threshold: null,
    can_continue: false,
    size_bytes: 1000,
    time: "2026-12-24T09:30:00.000+08:00",
    used_by: ["top"],
};

const RUNNING: GpuCheck = gpuCheck({
    state: "running",
    finished_at: null,
    progress: { fraction: 0.3, remaining_sec: null },
    steps: gpuCheck().steps.map((s, i) => ({
        ...s,
        state: i < 4 ? "ok" : i === 4 ? "running" : "pending",
    })),
    compare: null,
    speed: null,
});

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await FakeStation.start(["top"]);
    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
    fake.tokens.set("tok-boss", { user: "boss", role: "admin" });
    fake.models = [MODEL];
    fake.acceleration = ACCELERATION;
    fake.setRunState("stopped");
});

test.afterEach(async () => {
    await fake.dispose();
});

async function open(page: Page, token: string, view = "模型") {
    await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: view, exact: true }).click();
}

const openTab = (page: Page) => page.getByRole("tab", { name: "显卡加速" }).click();
const last = () => fake.accelerationRequests.at(-1);

test("管理员装运行库", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    fake.acceleration = { ...ACCELERATION, state: "not_installed", runtime: null };
    // 真文件 76 MB，这里只看大小对不对。
    const wheel = Buffer.alloc(2 * 1024 * 1024, 7);
    fake.acceleration.package = { ...ACCELERATION.package!, size_bytes: wheel.length };
    await open(page, "tok-boss");
    await openTab(page);
    const note = page.getByTestId("acceleration-note");
    await expect(note).toHaveText("有能用的显卡，还没装 NVIDIA 的运行库。");
    await page.getByRole("button", { name: "装运行库" }).click();

    const dialog = page.getByRole("dialog", { name: "装显卡加速的运行库" });
    const links = dialog.getByRole("link");
    await expect(links).toHaveText([
        "从国内镜像下载",
        "从官方网站（PyPI）下载",
        "NVIDIA TensorRT for RTX License Agreement (2025-04-21)",
    ]);
    const install = dialog.getByRole("button", { name: "安装" });
    const file = dialog.getByLabel(/^2\. 选下好的文件/);
    await file.setInputFiles({ name: "half.whl", mimeType: "", buffer: wheel.subarray(0, 1e6) });
    await expect(dialog.getByRole("alert")).toContainText("不是要的文件，或者没下完");
    await file.setInputFiles({ name: "libs.whl", mimeType: "", buffer: wheel });
    await expect(dialog.getByRole("alert")).toBeHidden();
    await expect(install).toBeDisabled(); // 还没同意许可协议
    await dialog.getByLabel(/同意这份许可协议/).check();

    fake.accelerationReply = () => ({
        status: 400,
        body: { error: { code: "InvalidArgument", reason: "bad_runtime", message: "sha256" } },
    });
    await install.click();
    await expect(dialog.getByRole("alert")).toContainText("请重新下载");
    fake.accelerationReply = () => {
        fake.pushAcceleration({ state: "off", runtime: ACCELERATION.runtime }, "boss");
        return null;
    };
    await install.click();
    await expect(dialog).toBeHidden();
    expect(last()).toEqual({
        method: "POST",
        path: "/runtime",
        body: { upload: "up-1", accept_license: true },
    });
    // 同一个文件不重传。
    expect(fake.fileUploads).toEqual([{ name: "libs.whl", bytes: wheel.length }]);
    await expect(note).toContainText("先在下面选一个模型做显卡检查");
    await expect(page.getByRole("button", { name: "打开显卡加速" })).toBeDisabled();
    expect(violations).toEqual([]);
});

test("检查通过以后打开、关掉、删除", async ({ page }) => {
    await open(page, "tok-boss");
    await openTab(page);
    const check = page.getByRole("region", { name: "显卡检查" });
    await check.getByLabel("模型").selectOption("零件A-第3版");
    await check.getByLabel("用什么图比").selectOption("records");
    await check.getByLabel("测多久").selectOption("30min");
    fake.accelerationReply = () => {
        fake.gpuCheck = RUNNING;
        return { status: 202, body: { check: RUNNING } };
    };
    await check.getByRole("button", { name: "开始检查" }).click();
    await expect(check.getByTestId("step-compare")).toContainText("正在做");
    expect(last()?.body).toEqual({
        model: "零件A-第3版",
        images: { records: [42] },
        minutes: 30,
    });
    const turnOn = page.getByRole("button", { name: "打开显卡加速" });
    await expect(turnOn).toBeDisabled();

    fake.pushGpuCheck({ ...RUNNING, progress: { fraction: 0.7, remaining_sec: 600 } });
    await expect(check.getByText("还要约 10 分钟")).toBeVisible();
    fake.pushAcceleration({ check_needed: false, cache_bytes: 30 * 1024 * 1024 });
    fake.pushGpuCheck(gpuCheck());
    await expect(check.getByTestId("check-result")).toContainText("零件A-第3版通过");
    await expect(check.getByTestId("check-compare")).toContainText("14 个目标都对得上");
    await expect(check.getByTestId("check-speed").getByRole("row")).toHaveCount(3);
    await expect(check).toContainText("没有 NVIDIA 书面同意，许可协议不许公开");
    const downloading = page.waitForEvent("download");
    await check.getByRole("button", { name: "把结果存成文件" }).click();
    const download = await downloading;
    expect(download.suggestedFilename()).toBe("显卡检查-3.json");
    expect(JSON.parse(await readFile(await download.path(), "utf8"))).toEqual(gpuCheck());

    fake.accelerationReply = (_method, _path, body) => {
        const { enabled } = body as { enabled: boolean };
        fake.acceleration = { ...fake.acceleration, state: enabled ? "on" : "off" };
        return null;
    };
    await turnOn.click();
    await expect(page.getByTestId("acceleration-note")).toContainText("已打开");
    await page.getByRole("button", { name: "关掉显卡加速" }).click();
    await expect(turnOn).toBeEnabled();

    fake.accelerationReply = () => {
        fake.acceleration = { ...ACCELERATION, state: "not_installed", runtime: null };
        return { status: 204, body: null };
    };
    await page.getByRole("button", { name: "删除运行库" }).click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "删除" }).click();
    await expect(page.getByRole("button", { name: "装运行库" })).toBeVisible();
});

test("检查没通过、取消、开始不了；工程师不能装", async ({ page }) => {
    fake.gpuCheck = RUNNING;
    await open(page, "tok-eng");
    await openTab(page);
    await expect(page.getByText("装运行库、打开、关掉要管理员登录。")).toBeVisible();
    await expect(page.getByRole("button", { name: "打开显卡加速" })).toHaveCount(0);
    const check = page.getByRole("region", { name: "显卡检查" });
    fake.accelerationReply = () => {
        fake.pushGpuCheck({ ...RUNNING, state: "cancelled" });
        return { status: 204, body: null };
    };
    await check.getByRole("button", { name: "取消检查" }).click();
    await expect(check.getByTestId("check-result")).toContainText("取消了");
    expect(last()).toMatchObject({ method: "DELETE", path: "/check" });

    // 不选模型时只看显卡能不能用。
    fake.accelerationReply = () => ({
        status: 409,
        body: { error: { code: "FailedPrecondition", reason: "busy", message: "" } },
    });
    await check.getByRole("button", { name: "开始检查" }).click();
    await expect(check.getByRole("alert")).toContainText("等它做完再来");
    expect(last()?.body).toEqual({});

    const steps = gpuCheck().steps.map((s, i) => ({
        ...s,
        state: i < 4 ? "ok" : i === 4 ? "failed" : "skipped",
        error: i === 4 ? { code: "Internal", reason: "mismatch", message: "" } : null,
    })) as GpuCheck["steps"];
    fake.pushGpuCheck(gpuCheck({ id: 4, state: "failed", steps, speed: null }));
    await expect(check.getByTestId("check-failure")).toContainText("和 CPU 差得太多");
    await expect(check.getByTestId("step-speed")).toContainText("没做");

    // 没有样图时说清楚，不发请求。
    const sent = fake.accelerationRequests.length;
    await check.getByLabel("模型").selectOption("零件A-第3版");
    await check.getByLabel("用什么图比").selectOption("samples");
    await check.getByRole("button", { name: "开始检查" }).click();
    await expect(check.getByRole("alert")).toContainText("还没有样图");
    expect(fake.accelerationRequests).toHaveLength(sent);

    fake.setRunState("running");
    await expect(check.getByRole("button", { name: "开始检查" })).toBeDisabled();
    await expect(check).toContainText("正在运行，停止以后才能改、才能检查。");
});

test("没装这个组件的电脑上看不到；运行画面写明用的是显卡还是 CPU", async ({ page }) => {
    fake.acceleration = { ...ACCELERATION, state: "unavailable" };
    await open(page, "tok-eng");
    await expect(page.getByRole("heading", { name: "模型库" })).toBeVisible();
    await expect(page.getByRole("tab")).toHaveText(["模型库", "字模库"]);

    fake.pushAcceleration({ state: "on", check_needed: false });
    await expect(page.getByRole("tab")).toHaveText(["模型库", "字模库", "显卡加速"]);
    await page.getByRole("button", { name: "运行", exact: true }).click();
    const device = page.getByTestId("device");
    await expect(device).toHaveCount(0);
    fake.setRunState("starting");
    await expect(page.getByTestId("gpu-preparing")).toContainText("可能要几分钟");
    const top = fake.run.stations[0]!;
    fake.run.stations = [{ ...top, backends: [{ node: "find", backend: "infer.tensorrt" }] }];
    fake.setRunState("running");
    await expect(device).toHaveText("显卡");
    await expect(page.getByTestId("gpu-preparing")).toBeHidden();
    fake.run.stations = [{ ...top, backends: [{ node: "find", backend: "infer.openvino" }] }];
    fake.setRunState("running");
    await expect(device).toHaveText("CPU");
    await expect(device).toHaveAttribute("title", "find：infer.openvino");
});

for (const [width, height] of [
    [1366, 768],
    [1920, 1080],
] as const) {
    test(`截图 ${width}×${height}`, async ({ page }, testInfo) => {
        await page.setViewportSize({ width, height });
        fake.acceleration = { ...ACCELERATION, check_needed: false, cache_bytes: 31457280 };
        fake.gpuCheck = gpuCheck();
        await open(page, "tok-boss");
        await openTab(page);
        await expect(page.getByTestId("check-speed")).toBeVisible();
        await page.screenshot({ path: testInfo.outputPath("acceleration.png") });
        fake.pushAcceleration({ state: "outdated" });
        await page.getByRole("button", { name: "重新装运行库" }).click();
        await expect(page.getByRole("dialog")).toBeVisible();
        await page.screenshot({ path: testInfo.outputPath("runtime.png") });
    });
}
