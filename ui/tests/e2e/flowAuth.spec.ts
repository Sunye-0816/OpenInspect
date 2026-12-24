// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 报告 06：编辑流程期间登录失效（WebSocket 4401、HTTP 401）时，不重建流程页也不换成登录页，
// 保留未保存草稿（只读），弹出登录对话框；期间不发试跑、保存、续期请求；
// 同账号重登后按丢锁处理（显示“重新锁上”），重新锁上可保存；换账号或取消登录先确认“丢掉改动”。

import { expect, type Page, test } from "@playwright/test";
import type { OperatorInfo } from "../../src/api/types";
import { FakeStation, flowFile, gradient } from "./fakeStation";
import { login, watchPolicyViolations } from "./pages";

const OPERATORS: OperatorInfo[] = [
    {
        name: "locate.shape_match",
        label: "形状匹配",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "",
        side_effects: false,
        inputs: [{ name: "image", type: "Image", label: "图像" }],
        outputs: [{ name: "pose", type: "Pose2D", label: "位姿" }],
        params: [
            {
                name: "min_score",
                label: "最低分",
                description: "",
                type: "double",
                default: 0.6,
                min: 0.1,
                max: 1,
                unit: "",
                choices: [],
                advanced: false,
            },
        ],
    },
];

const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [
        {
            id: "locate",
            op: "locate.shape_match",
            inputs: { image: "input.image" },
            params: { min_score: 0.6 },
        },
    ],
};

const EXPIRED_NOTE = "登录已失效（服务重启过，或者账号改了）。重新登录后接着改，改动还留着。";

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await FakeStation.start(["top"]);
    fake.setRunState("stopped");
    fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
    fake.flows.set("top", flowFile("top", FLOW));
    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
    fake.users.set("eng", { password: "eng-password", role: "engineer" });
    fake.users.set("lin", { password: "lin-password", role: "engineer" });
    fake.frames.set("top", [
        {
            info: {
                seq: 1,
                frame_id: 1,
                time: "2026-12-11T09:00:01.000+08:00",
                width: 64,
                height: 64,
                channels: 1,
                depth: "u8",
            },
            image: gradient(64, 64),
        },
    ]);
});

test.afterEach(async () => {
    await fake.dispose();
});

async function openAndEditScore(page: Page, value: string) {
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    const { socket } = await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(page.getByTestId("rf__node-locate")).toBeVisible();
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-finish")).toBeVisible();

    await page.getByTestId("rf__node-locate").locator(".flow-node-head").click();
    const input = page.getByTestId("param-panel").locator('[data-param="min_score"] input');
    await expect(input).toHaveValue("0.6");
    await input.fill(value);
    await input.press("Enter");
    await expect(page.getByTestId("flow-save")).toBeEnabled();
    return { socket, input };
}

test("06：登录失效（WS 4401）保留草稿且停发请求，同账号重登后重新锁上并保存", async ({ page }) => {
    await page.clock.install();
    const violations = watchPolicyViolations(page);
    // 要求登录的服务也不能直接换成整页 LoginPage。
    fake.loginRequired = true;
    const { socket, input } = await openAndEditScore(page, "0.85");

    // 打开试跑面板并勾选“改了就试跑”，先跑一次。
    await page.getByTestId("flow-try-toggle").click();
    await page.getByTestId("try-auto").check();
    await page.clock.fastForward(600);
    await expect.poll(() => fake.tryRequests.length).toBe(1);
    await expect(page.getByTestId("try-status")).toContainText("跑完了");

    const locksBefore = fake.lockRequests.length;
    const triesBefore = fake.tryRequests.length;
    const savesBefore = fake.flowSaves.length;

    // 模拟服务重启 / 令牌失效。
    fake.tokens.delete("tok-eng");
    fake.flowLocks.clear();
    socket.close(4401);

    const dialog = page.getByRole("dialog", { name: "登录" });
    await expect(dialog).toBeVisible();
    await expect(dialog).toContainText(EXPIRED_NOTE);
    // 草稿和流程图还在，没有换成登录页。
    await expect(page.locator(".login-page")).toHaveCount(0);
    await expect(input).toHaveValue("0.85");
    await expect(input).toBeDisabled();
    await expect(page.getByTestId("flow-save")).toBeDisabled();
    await expect(page.getByTestId("try-run")).toBeDisabled();

    // 失效期间不发续期、试跑、保存请求。
    await page.clock.fastForward(35_000);
    await page.waitForTimeout(200);
    expect(fake.lockRequests).toHaveLength(locksBefore);
    expect(fake.tryRequests).toHaveLength(triesBefore);
    expect(fake.flowSaves).toHaveLength(savesBefore);

    // 同一个账号重新登录：流程页不重建，草稿还在，显示“重新锁上”。
    await login(page, "eng", "eng-password");
    const reconnected = await fake.accept();
    expect(reconnected.hello.token).not.toBeNull();
    expect(reconnected.hello.token).not.toBe("tok-eng");
    await expect(dialog).toBeHidden();
    await expect(input).toHaveValue("0.85");
    await expect(page.getByTestId("flow-lock-status")).toContainText("登录失效过");
    await expect(page.getByTestId("flow-relock")).toBeVisible();
    await expect(page.getByTestId("flow-relock")).toBeEnabled();

    // 重新锁上后保存，确认写回的是改过的参数。
    await page.getByTestId("flow-relock").click();
    await expect(page.getByTestId("flow-save")).toBeEnabled();
    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-saved")).toContainText("保存好了");
    expect(fake.flowSaves).toHaveLength(1);
    const saved = fake.flowSaves[0]?.content as {
        nodes: { id: string; params?: { min_score?: number } }[];
    };
    expect(saved.nodes.find((n) => n.id === "locate")?.params?.min_score).toBe(0.85);
    expect(violations).toEqual([]);
});

test("06：HTTP 401 失效后取消登录或换账号先确认丢掉改动，不确认留在只读草稿", async ({ page }) => {
    const { input } = await openAndEditScore(page, "0.77");

    // 令牌作废后点保存，触发 HTTP 401。
    fake.tokens.delete("tok-eng");
    fake.flowLocks.clear();
    await page.getByTestId("flow-save").click();

    const dialog = page.getByRole("dialog", { name: "登录" });
    await expect(dialog).toBeVisible();
    await expect(dialog).toContainText(EXPIRED_NOTE);
    await expect(input).toHaveValue("0.77");

    // 点取消：先问要不要丢掉改动；点取消留在只读草稿，可以再点登录。
    await dialog.getByRole("button", { name: "取消" }).click();
    const confirm = page.getByRole("dialog");
    await expect(confirm).toBeVisible();
    await expect(confirm.getByRole("button", { name: "丢掉改动" })).toBeVisible();
    await confirm.getByRole("button", { name: "取消" }).click();
    await expect(confirm).toBeHidden();
    await expect(input).toHaveValue("0.77");
    await expect(input).toBeDisabled();
    await expect(page.getByTestId("flow-relogin")).toBeVisible();

    // 换用另一个账号登录：先问要不要丢掉改动；点取消继续留在只读草稿并作废新令牌。
    await page.getByTestId("flow-relogin").click();
    await expect(dialog).toBeVisible();
    await login(page, "lin", "lin-password");
    await expect(confirm).toBeVisible();
    await expect(confirm).toContainText("lin");
    await expect(confirm.getByRole("button", { name: "丢掉改动" })).toBeVisible();
    await confirm.getByRole("button", { name: "取消" }).click();
    await expect(confirm).toBeHidden();
    await expect(input).toHaveValue("0.77");
    await expect.poll(() => fake.tokens.size).toBe(0);

    // 再次换账号并确认丢掉改动：重建流程页，不再显示上一个用户的草稿。
    await page.getByRole("button", { name: "登录", exact: true }).click();
    await expect(dialog).toBeVisible();
    await login(page, "lin", "lin-password");
    await expect(confirm.getByRole("button", { name: "丢掉改动" })).toBeVisible();
    await confirm.getByRole("button", { name: "丢掉改动" }).click();
    const switched = await fake.accept();
    expect(switched.hello.token).toMatch(/^tok-lin-/);
    await expect(page.getByTestId("user")).toHaveText("lin · 工程师");
    await expect(page.getByTestId("flow-edit")).toBeVisible();

    // 重新进入编辑确认是磁盘上的旧值 0.6，而不是上一个用户的 0.77。
    await page.getByTestId("flow-edit").click();
    await page.getByTestId("rf__node-locate").locator(".flow-node-head").click();
    await expect(
        page.getByTestId("param-panel").locator('[data-param="min_score"] input'),
    ).toHaveValue("0.6");
});

test("06：要求登录时取消重登并丢掉改动切到登录页；无改动时失效按原样重置", async ({ page }) => {
    // 1) 要求登录 + 有未保存改动 + 取消重登确认丢掉 -> 切到整页登录页。
    fake.loginRequired = true;
    const { socket } = await openAndEditScore(page, "0.91");
    fake.tokens.delete("tok-eng");
    fake.flowLocks.clear();
    socket.close(4401);

    const dialog = page.getByRole("dialog", { name: "登录" });
    await expect(dialog).toBeVisible();
    await dialog.getByRole("button", { name: "取消" }).click();
    await page.getByRole("button", { name: "丢掉改动" }).click();
    await expect(page.locator(".login-page")).toBeVisible();
    await expect(page.getByTestId("rf__node-locate")).toHaveCount(0);

    // 2) 本机 + 进入编辑但没有未保存改动 -> 失效后不弹登录框，直接回到本机操作工。
    fake.loginRequired = false;
    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
    await page.goto(fake.url());
    const clean = await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(page.getByTestId("rf__node-locate")).toBeVisible();
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-finish")).toBeVisible();

    fake.tokens.delete("tok-eng");
    fake.flowLocks.clear();
    clean.socket.close(4401);
    await expect(page.getByTestId("notice")).toContainText("请重新登录");
    await expect(page.getByRole("dialog", { name: "登录" })).toHaveCount(0);
    await fake.accept();
    await expect(page.getByTestId("user")).toHaveText("本机（未登录） · 操作工");
    await expect(page.getByTestId("flow-edit")).toBeDisabled();
});
