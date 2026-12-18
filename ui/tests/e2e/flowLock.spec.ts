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
    const racer = { lock: { ...other, id: "lock-racer", user: "wang" }, token: null };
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

test("锁过期以后续期：发带编号的 POST，收到 lock_lost 变成只读且服务上没有新锁", async ({
    page,
}) => {
    await page.clock.install();
    await openAsEngineer(page);

    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);
    const firstId = fake.flowLocks.get(flowPath("top"))?.lock.id;
    expect(firstId).toBeTruthy();

    // 模拟服务上锁过期且界面尚未收到推送，30 秒后触发续期。
    fake.flowLocks.delete(flowPath("top"));
    await page.clock.fastForward(30_000);
    await expect(page.getByTestId("flow-relock")).toBeVisible();
    await expect(page.getByTestId("flow-lock-status")).toContainText("锁已经解开了");
    expect(fake.lockCalls).toEqual([
        { method: "POST", station: "top", id: null },
        { method: "POST", station: "top", id: firstId },
    ]);
    // 续期遇到 lock_lost 不会悄悄新建一把锁。
    expect(fake.flowLocks.size).toBe(0);
});

test("锁丢过、别人锁上以后点完成或切换工位：发的 DELETE 带旧编号，别人的锁还在（工程师和管理员）", async ({
    page,
}) => {
    for (const account of [
        { user: "eng", role: "engineer" as const },
        { user: "admin", role: "admin" as const },
    ]) {
        fake.lockRequests.length = 0;
        fake.lockCalls.length = 0;
        fake.flowLocks.clear();
        fake.tokens.set("tok-eng", account);
        await openAsEngineer(page);
        const oldIds: Record<string, string> = {};
        const otherIds: Record<string, string> = {};
        for (const station of ["top", "side"]) {
            await page.getByTestId("flow-edit").click();
            await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);
            oldIds[station] = fake.flowLocks.get(flowPath(station))?.lock.id ?? "";
            expect(oldIds[station]).not.toBe("");
            fake.flowLocks.delete(flowPath(station));
            otherIds[station] = fake.lockFlowAsOther(station, "lin").id;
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
        await expect.poll(() => fake.lockCalls.length).toBe(4);
        expect(fake.lockCalls).toEqual([
            { method: "POST", station: "top", id: null },
            { method: "DELETE", station: "top", id: oldIds.top },
            { method: "POST", station: "side", id: null },
            { method: "DELETE", station: "side", id: oldIds.side },
        ]);
        expect(fake.flowLocks.get(flowPath("top"))?.lock.id).toBe(otherIds.top);
        expect(fake.flowLocks.get(flowPath("side"))?.lock.id).toBe(otherIds.side);
    }
});

test("管理员强制解锁：确认按编号解开，取消不发请求，期间换人不动新锁；工程师看不到按钮", async ({
    page,
}) => {
    // 1. 工程师看不到“强制解锁”。
    const linLock = fake.lockFlowAsOther("top", "lin");
    await openAsEngineer(page);
    await expect(page.getByTestId("flow-lock-status")).toContainText("lin 正在改");
    await expect(page.getByTestId("flow-break-lock")).toHaveCount(0);

    // 2. 管理员看到“强制解锁”：取消不发请求，确认按编号解开。
    fake.tokens.set("tok-eng", { user: "admin", role: "admin" });
    await openAsEngineer(page);
    await expect(page.getByTestId("flow-break-lock")).toBeVisible();
    await page.getByTestId("flow-break-lock").click();
    const confirm = page.getByTestId("confirm-dialog");
    await expect(confirm).toContainText(
        "解开 lin 的锁？对方没保存的改动将保存不了，对方那边会变成只读。",
    );
    await confirm.getByRole("button", { name: "取消" }).click();
    expect(fake.lockCalls).toEqual([]);
    expect(fake.flowLocks.get(flowPath("top"))?.lock.id).toBe(linLock.id);

    await page.getByTestId("flow-break-lock").click();
    await confirm.getByRole("button", { name: "强制解锁" }).click();
    await expect(page.getByTestId("flow-edit")).toBeEnabled();
    await expect(page.getByTestId("flow-break-lock")).toHaveCount(0);
    expect(fake.lockCalls).toEqual([{ method: "DELETE", station: "top", id: linLock.id }]);
    expect(fake.flowLocks.size).toBe(0);

    // 3. 确认对话框打开期间锁换了人：确认发的仍是旧编号，不解开新锁，界面照常显示新的人。
    const linLock2 = fake.lockFlowAsOther("top", "lin");
    await expect(page.getByTestId("flow-break-lock")).toBeVisible();
    await page.getByTestId("flow-break-lock").click();
    await expect(confirm).toContainText("解开 lin 的锁？");
    fake.releaseFlowLock("top");
    const wangLock = fake.lockFlowAsOther("top", "wang");
    await confirm.getByRole("button", { name: "强制解锁" }).click();
    await expect.poll(() => fake.lockCalls.length).toBe(2);
    expect(fake.lockCalls[1]).toEqual({ method: "DELETE", station: "top", id: linLock2.id });
    expect(fake.flowLocks.get(flowPath("top"))?.lock.id).toBe(wangLock.id);
    await expect(page.getByTestId("flow-lock-status")).toContainText("wang 正在改");
});

test("管理员点编辑正在锁定期间，不显示强制解锁按钮", async ({ page }) => {
    fake.tokens.set("tok-eng", { user: "admin", role: "admin" });
    await openAsEngineer(page);

    let releaseLock!: () => void;
    fake.lockReplyGate = new Promise<void>((resolve) => {
        releaseLock = resolve;
    });
    try {
        await page.getByTestId("flow-edit").click();
        await expect(page.getByTestId("flow-edit")).toHaveText("正在锁定…");
        // WebSocket 已推来刚拿到的这把锁，但 POST /lock 的 HTTP 回复还在路上（acquiring）。
        await expect(page.getByTestId("flow-lock-status")).toContainText("admin 正在改");
        await expect(page.getByTestId("flow-break-lock")).toHaveCount(0);
    } finally {
        fake.lockReplyGate = null;
        releaseLock();
    }
    await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);
    await expect(page.getByTestId("flow-break-lock")).toHaveCount(0);
});

test("真的检测服务：锁定、按编号续期不变、完成后解锁", async ({ page }) => {
    const station = await TestStation.start();
    try {
        await page.clock.install();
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
        const id = held[0]?.id ?? "";
        expect(id).toMatch(/^[0-9a-f]{32}$/);

        // 30 秒续期：发带 ?id= 的 POST，续期后编号不变。
        const renewResp = page.waitForResponse(
            (r) =>
                r.request().method() === "POST" &&
                r.url().includes(`/api/v1/stations/gray/flow/lock?id=${id}`),
        );
        await page.clock.fastForward(30_000);
        const resp = await renewResp;
        expect(resp.status()).toBe(200);
        const renewed = (await resp.json()) as { lock: LockInfo };
        expect(renewed.lock.id).toBe(id);
        expect((await locks())[0]?.id).toBe(id);

        // 完成后按编号解锁，锁解开。
        const unlockResp = page.waitForResponse(
            (r) =>
                r.request().method() === "DELETE" &&
                r.url().includes(`/api/v1/stations/gray/flow/lock?id=${id}`),
        );
        await page.getByTestId("flow-finish").click();
        expect((await unlockResp).status()).toBe(204);
        await expect(page.getByTestId("flow-edit")).toBeEnabled();
        await expect.poll(locks).toEqual([]);
    } finally {
        await station.dispose();
    }
});

test("04：编辑中工位改绑到别的流程文件，保留草稿变只读、停止续期和保存，完成和切页按旧编号解锁不动别人的锁", async ({
    page,
}) => {
    await page.clock.install();
    fake.setRunState("stopped");
    fake.tokens.set("tok-eng", { user: "admin", role: "admin" });
    // 工程师锁着 side 用的 side.json。
    const otherLock = fake.lockFlowAsOther("side", "lin");
    await openAsEngineer(page);

    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);
    const topLockId = fake.flowLocks.get(flowPath("top"))?.lock.id ?? "";
    expect(topLockId).not.toBe("");
    // 做一点草稿改动（加一个节点），确认改绑后草稿留着。
    await page.getByTestId("flow-palette").locator('[data-op="locate.shape_match"]').click();
    await expect(page.getByTestId("rf__node-shape_match")).toBeVisible();
    await expect(page.getByTestId("flow-save")).toBeEnabled();

    // 发起一次续期并扣住回复，模拟延迟回复在改绑后才到达。
    let releaseRenew!: () => void;
    const renewGate = new Promise<void>((resolve) => (releaseRenew = resolve));
    await page.route(
        "**/api/v1/stations/top/flow/lock*",
        async (route) => {
            if (route.request().method() !== "POST") {
                await route.continue();
                return;
            }
            const response = await route.fetch();
            await renewGate;
            await route.fulfill({ response });
        },
        { times: 1 },
    );
    await page.clock.fastForward(30_000);
    await expect.poll(() => fake.lockRequests).toEqual(["POST top", "POST top"]);

    // 另一会话改了工位文件，把 top 改绑到 side.json（林工正锁着它）。
    const reboundFile = flowFile("top", FLOW);
    fake.flows.set("top", {
        status: 200,
        body: { ...(reboundFile.body as object), path: flowPath("side"), shared_with: ["side"] },
    });
    fake.changeStationFile("other");

    // 变成只读，提示工位改用别的流程文件，草稿还在，保存/撤销不可用，也没有“重新锁上”。
    await expect(page.getByTestId("flow-lock-status")).toContainText("这个工位改用别的流程文件了");
    await expect(page.getByTestId("rf__node-shape_match")).toBeVisible();
    await expect(page.getByTestId("flow-save")).toBeDisabled();
    await expect(page.getByTestId("flow-undo")).toBeDisabled();
    await expect(page.getByTestId("flow-relock")).toHaveCount(0);
    await page.getByTestId("flow-try-toggle").click();
    await expect(page.getByTestId("try-run")).toBeDisabled();
    await expect(page.getByTestId("try-run")).toHaveAttribute(
        "title",
        "这个工位改用别的流程文件了，不能继续按原草稿试跑。",
    );
    await page.getByTestId("flow-try-toggle").click();

    // 放行刚才延迟的续期回复：不能让页面重新变成可编辑。
    releaseRenew();
    await page.waitForTimeout(100);
    await expect(page.getByTestId("flow-save")).toBeDisabled();
    await expect(page.getByTestId("flow-lock-status")).toContainText("这个工位改用别的流程文件了");

    // 再过 60 秒也不再发续期请求。
    await page.clock.fastForward(60_000);
    await page.waitForTimeout(200);
    expect(fake.lockRequests).toEqual(["POST top", "POST top"]);

    // 点“完成”丢掉改动：发带旧编号的 DELETE top，林工对 side.json 的锁完好保留。
    await page.getByTestId("flow-finish").click();
    await page.getByTestId("confirm-dialog").getByRole("button", { name: "丢掉改动" }).click();
    await expect(page.getByTestId("flow-lock-status")).toContainText("lin 正在改");
    expect(fake.lockCalls).toEqual([
        { method: "POST", station: "top", id: null },
        { method: "POST", station: "top", id: topLockId },
        { method: "DELETE", station: "top", id: topLockId },
    ]);
    expect(fake.flowLocks.get(flowPath("side"))?.lock.id).toBe(otherLock.id);

    // 再测离开页面场景：给 side 换成别的流程文件，改绑后切到运行页也发带旧编号的 DELETE，林工的锁还在。
    const thirdPath = "D:/OpenInspect/一号线/flows/extra.json";
    fake.flows.set("side", {
        status: 200,
        body: { ...(flowFile("side", FLOW).body as object), path: thirdPath },
    });
    await page.getByTestId("flow-station").selectOption("side");
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);
    const extraLockId = fake.flowLocks.get(thirdPath)?.lock.id ?? "";
    expect(extraLockId).not.toBe("");
    fake.flows.set("side", {
        status: 200,
        body: { ...(flowFile("side", FLOW).body as object), path: flowPath("side") },
    });
    fake.changeStationFile("other");
    await expect(page.getByTestId("flow-lock-status")).toContainText("这个工位改用别的流程文件了");
    await page.getByRole("button", { name: "运行", exact: true }).click();
    await expect.poll(() => fake.lockCalls.length).toBe(5);
    expect(fake.lockCalls.at(-1)).toEqual({ method: "DELETE", station: "side", id: extraLockId });
    expect(fake.flowLocks.get(flowPath("side"))?.lock.id).toBe(otherLock.id);
});

test("04：工位文件一时有错或核对出错时暂停续期和保存，不锁死成改绑；改好或点重新核对后恢复保存", async ({
    page,
}) => {
    await page.clock.install();
    fake.setRunState("stopped");
    await openAsEngineer(page);

    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(HELD);
    // 改节点 ID 制造合法草稿。
    await page.getByTestId("rf__node-locate").locator(".flow-node-head").click();
    const idInput = page.getByTestId("param-panel").getByLabel("节点 ID");
    await idInput.fill("locate1");
    await idInput.press("Enter");
    await expect(page.getByTestId("flow-save")).toBeEnabled();

    // 1. 工位文件一时有错（409 station_file_invalid）：提示核对不了、暂停续期和保存，但不锁死成“改用别的流程文件了”。
    fake.flows.set("top", {
        status: 409,
        body: {
            error: {
                code: "FailedPrecondition",
                reason: "station_file_invalid",
                message: "bad json",
            },
        },
    });
    fake.changeStationFile("other");
    await expect(page.getByTestId("flow-config-error")).toContainText("工位文件有错");
    await expect(page.getByTestId("flow-lock-status")).not.toContainText(
        "这个工位改用别的流程文件了",
    );
    await expect(page.getByTestId("flow-save")).toBeDisabled();
    await page.clock.fastForward(60_000);
    await page.waitForTimeout(150);
    expect(fake.lockRequests).toEqual(["POST top"]);

    // 工位文件改好、路径没变，收到下一次 config_changed 后自动核对通过并恢复保存。
    fake.flows.set("top", flowFile("top", FLOW));
    fake.changeStationFile("other");
    await expect(page.getByTestId("flow-config-error")).toHaveCount(0);
    await expect(page.getByTestId("flow-save")).toBeEnabled();
    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    expect(fake.flowSaves).toHaveLength(1);

    // 2. 其它核对失败（如 500）：同样暂停续期和保存，点“重新核对”恢复后再保存。
    const savedReply = fake.flows.get("top")!;
    await page.getByTestId("rf__node-locate1").locator(".flow-node-head").click();
    await idInput.fill("locate2");
    await idInput.press("Enter");
    await expect(page.getByTestId("flow-save")).toBeEnabled();

    fake.flows.set("top", {
        status: 500,
        body: { error: { code: "Internal", reason: "", message: "disk busy" } },
    });
    fake.changeStationFile("other");
    await expect(page.getByTestId("flow-config-error")).toBeVisible();
    await expect(page.getByTestId("flow-save")).toBeDisabled();
    const lockCountBefore = fake.lockRequests.length;
    await page.clock.fastForward(60_000);
    await page.waitForTimeout(150);
    expect(fake.lockRequests).toHaveLength(lockCountBefore);

    fake.flows.set("top", savedReply);
    await page.getByTestId("flow-config-recheck").click();
    await expect(page.getByTestId("flow-config-error")).toHaveCount(0);
    await expect(page.getByTestId("flow-save")).toBeEnabled();
    await page.getByTestId("flow-save").click();
    await expect(page.getByTestId("flow-saved")).toBeVisible();
    expect(fake.flowSaves).toHaveLength(2);
});
