// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 改流程用的锁：操作工不能改；工程师点“编辑”锁定、每 30 秒续期、点“完成”解锁；别人在改时写明是谁、从什么
// 时候开始；锁丢了（被管理员解开、别人锁上了）时变成只读，可以重新锁上；离开流程页时解锁。前几个用假服务，
// 最后一个用真的 oi_station。

import { expect, type Page, test } from "@playwright/test";
import type { LockInfo, OperatorInfo } from "../../src/api/types";
import { FakeStation, flowFile, flowPath } from "./fakeStation";
import { watchPolicyViolations } from "./pages";
import { TestStation } from "./station";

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
        params: [],
    },
];

const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [{ id: "locate", op: "locate.shape_match", inputs: { image: "input.image" } }],
};

const HELD = "正在改：这个流程锁在你手里，别人这时不能改。";

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await FakeStation.start(["top", "side"]);
    fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
    fake.flows.set("top", flowFile("top", FLOW));
    fake.flows.set("side", flowFile("side", FLOW));
    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
});

test.afterEach(async () => {
    await fake.dispose();
});

async function openAsEngineer(page: Page) {
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    const { socket } = await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(page.getByTestId("rf__node-locate")).toBeVisible();
    return socket;
}

function holderText(lock: LockInfo): string {
    return `${lock.user} 正在改这个流程（从 ${lock.acquired_at.slice(0, 19).replace("T", " ")} 开始，${lock.client}）`;
}

test("操作工不能改：编辑按钮是灰的，写明要工程师登录", async ({ page }) => {
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(page.getByTestId("flow-edit")).toBeDisabled();
    await expect(page.getByTestId("flow-lock-status")).toHaveText("要改流程，先用工程师账号登录。");
    expect(fake.lockRequests).toEqual([]);
});

test("工程师：编辑时锁定，每 30 秒续期，完成时解锁", async ({ page }) => {
    await page.clock.install();
    const violations = watchPolicyViolations(page);
    await openAsEngineer(page);

    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);
    await expect(page.getByTestId("flow-finish")).toBeVisible();
    expect(fake.lockRequests).toEqual(["POST top"]);
    expect(fake.flowLocks.get(flowPath("top"))?.lock.user).toBe("eng");

    // 服务推来的是自己的锁，不算别人在改。
    await page.clock.fastForward(1000);
    await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);

    await page.clock.fastForward(30_000);
    await expect.poll(() => fake.lockRequests).toEqual(["POST top", "POST top"]);
    await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);

    await page.getByTestId("flow-finish").click();
    await expect(page.getByTestId("flow-edit")).toBeEnabled();
    await expect(page.getByTestId("flow-lock-status")).toHaveText("");
    expect(fake.lockRequests).toEqual(["POST top", "POST top", "DELETE top"]);
    expect(fake.flowLocks.size).toBe(0);
    // 解锁以后不再续期（等一会儿，发出去的请求也该到了）。
    await page.clock.fastForward(60_000);
    await page.waitForTimeout(300);
    expect(fake.lockRequests).toHaveLength(3);
    expect(violations).toEqual([]);
});

test("别人在改：写明是谁、从什么时候开始，解开以后能改；点编辑时刚被别人锁上也说明", async ({
    page,
}) => {
    const other = fake.lockFlowAsOther("top", "lin");
    await openAsEngineer(page);
    await expect(page.getByTestId("flow-lock-status")).toHaveText(`${holderText(other)}。`);
    await expect(page.getByTestId("flow-edit")).toBeDisabled();
    // 别的工位的流程不受影响。
    await page.getByTestId("flow-station").selectOption("side");
    await expect(page.getByTestId("flow-edit")).toBeEnabled();
    await expect(page.getByTestId("flow-lock-status")).toHaveText("");
    await page.getByTestId("flow-station").selectOption("top");
    await expect(page.getByTestId("flow-edit")).toBeDisabled();

    fake.releaseFlowLock("top");
    await expect(page.getByTestId("flow-edit")).toBeEnabled();
    await expect(page.getByTestId("flow-lock-status")).toHaveText("");

    // 页面还没收到推送时别人先锁上了：锁定失败，说明是谁。
    const racer = { lock: { ...other, user: "wang" }, token: null };
    fake.flowLocks.set(flowPath("top"), racer);
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-error")).toHaveText(
        `${holderText(racer.lock)}，等改完再锁。`,
    );
    await expect(page.getByTestId("flow-edit")).toBeVisible();
    await expect(page.getByTestId("flow-finish")).toHaveCount(0);
});

test("锁丢了变成只读，可以重新锁上；换工位、离开流程页时解锁", async ({ page }) => {
    await openAsEngineer(page);
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);

    // 管理员解开了。
    fake.releaseFlowLock("top");
    await expect(page.getByTestId("flow-lock-status")).toHaveText(
        "锁已经解开了（过期了，或者被管理员解开了），现在只能看。改动还留着，重新锁上就能接着改。",
    );
    await page.getByTestId("flow-relock").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);
    expect(fake.lockRequests).toEqual(["POST top", "POST top"]);

    // 锁过期以后被别人锁上了。
    fake.flowLocks.delete(flowPath("top"));
    const other = fake.lockFlowAsOther("top", "lin");
    await expect(page.getByTestId("flow-lock-status")).toHaveText(
        `${holderText(other)}，现在只能看。改动还留着，重新锁上就能接着改。`,
    );
    // 别人还锁着：重新锁不上，还是只读。
    await page.getByTestId("flow-relock").click();
    await expect(page.getByTestId("flow-lock-error")).toHaveText(
        `${holderText(other)}，等改完再锁。`,
    );
    await expect(page.getByTestId("flow-relock")).toBeVisible();
    fake.releaseFlowLock("top");

    // 换工位时解开原来的锁。
    await page.getByTestId("flow-relock").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);
    await page.getByTestId("flow-station").selectOption("side");
    await expect.poll(() => fake.lockRequests.at(-1)).toBe("DELETE top");
    expect(fake.flowLocks.size).toBe(0);

    // 离开流程页时也解锁。
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);
    await page.getByRole("button", { name: "运行", exact: true }).click();
    await expect.poll(() => fake.lockRequests.at(-1)).toBe("DELETE side");
    expect(fake.flowLocks.size).toBe(0);
});

test("管理员丢锁后点完成或切换工位，不发送会强制解开别人锁的请求", async ({ page }) => {
    fake.tokens.set("tok-eng", { user: "admin", role: "admin" });
    await openAsEngineer(page);
    for (const station of ["top", "side"]) {
        await page.getByTestId("flow-edit").click();
        await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);
        fake.flowLocks.delete(flowPath(station));
        fake.lockFlowAsOther(station, "lin");
        await expect(page.getByTestId("flow-relock")).toBeVisible();
        if (station === "top") {
            await page.getByTestId("flow-finish").click();
            await expect(page.getByTestId("flow-edit")).toBeDisabled();
            await page.getByTestId("flow-station").selectOption("side");
        } else {
            await page.getByTestId("flow-station").selectOption("top");
            await expect(page.getByTestId("flow-lock-status")).toContainText("lin 正在改");
        }
    }
    expect(fake.lockRequests).toEqual(["POST top", "POST side"]);
});

test("真的检测服务：锁定、解锁", async ({ page }) => {
    const station = await TestStation.start();
    try {
        const token = await station.login();
        const locks = async () => {
            const res = await fetch(`${station.url()}api/v1/locks`, {
                headers: { Authorization: `Bearer ${token}` },
            });
            return ((await res.json()) as { locks: LockInfo[] }).locks;
        };
        await page.addInitScript(
            (t) => sessionStorage.setItem("openinspect.token", t),
            await station.login(),
        );
        await page.goto(station.url());
        await page.getByRole("button", { name: "流程", exact: true }).click();
        await page.getByTestId("flow-edit").click();
        await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);
        const held = await locks();
        expect(held.map((l) => [l.target, l.user, l.stations])).toEqual([
            ["flow", "eng", ["gray"]],
        ]);

        await page.getByTestId("flow-finish").click();
        await expect(page.getByTestId("flow-edit")).toBeEnabled();
        await expect.poll(locks).toEqual([]);
    } finally {
        await station.dispose();
    }
});
