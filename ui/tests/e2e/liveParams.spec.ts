// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面右侧“调参数”栏（任务 041，接口文档 3.30）：改一项应用、改回去（未写过的发 null，只管最近一次）、
// 改两个节点、非法数字、全部错误情况（stopping、locked、lock_required、锁丢失、revision_mismatch、
// needs_stop、flow_file_changed、带 node/param 的加载错、网络中断与超时）、别人锁着、操作员看不到按钮、
// 共用流程提示、外部 config_changed、无参数流程、停机时改参数、打开栏时预览图照样更新。用假服务。

import { expect, type Page, test } from "@playwright/test";
import type { OperatorInfo, ParamInfo, PortInfo } from "../../src/api/types";
import { cycle, encodeImage, FakeStation, flowFile, flowPath, gradient } from "./fakeStation";
import { watchPolicyViolations } from "./pages";

function port(name: string, type: string, label: string): PortInfo {
    return { name, type, label };
}

function param(p: Partial<ParamInfo> & Pick<ParamInfo, "name" | "label" | "type">): ParamInfo {
    return {
        description: `${p.name} for live params tests`,
        default: "",
        unit: "",
        choices: [],
        advanced: false,
        ...p,
    };
}

const OPERATORS: OperatorInfo[] = [
    {
        name: "detect.rf_detr",
        label: "目标检测",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "Detector",
        side_effects: false,
        inputs: [port("image", "Image", "图像")],
        outputs: [port("detections", "std::vector<Detection>", "目标")],
        params: [
            param({ name: "model_path", label: "模型", type: "std::string", needs_stop: true }),
            param({
                name: "score_threshold",
                label: "置信度阈值",
                type: "double",
                default: 0.5,
                min: 0,
                max: 1,
            }),
            param({
                name: "max_detections",
                label: "最多检出",
                type: "std::int64_t",
                default: 100,
                min: 1,
                max: 1000,
                advanced: true,
            }),
        ],
    },
    {
        name: "measure.width",
        label: "测宽",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "Measure width",
        side_effects: false,
        inputs: [port("image", "Image", "图像")],
        outputs: [port("measurements", "std::vector<Measurement>", "测量值")],
        params: [
            param({
                name: "lower",
                label: "下限",
                type: "double",
                default: 11.95,
                min: 0,
                max: 100,
                unit: "mm",
            }),
            param({
                name: "upper",
                label: "上限",
                type: "double",
                default: 12.05,
                min: 0,
                max: 100,
                unit: "mm",
            }),
        ],
    },
    {
        name: "io.modbus_tcp",
        label: "写 PLC",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "PLC",
        side_effects: true,
        inputs: [],
        outputs: [],
        params: [param({ name: "host", label: "PLC 地址", type: "std::string", default: "" })],
    },
];

const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [
        {
            id: "detect",
            op: "detect.rf_detr",
            inputs: { image: "input.image" },
            params: { model_path: "models/a/model.onnx", score_threshold: 0.4 },
        },
        {
            id: "gauge",
            op: "measure.width",
            inputs: { image: "input.image" },
            params: { lower: 11.95, upper: 12.05 },
        },
        {
            id: "plc",
            op: "io.modbus_tcp",
            inputs: {},
            params: { host: "192.168.1.20" },
        },
    ],
};

const INITIAL_REV = "0123456789abcdef";

function setupFlow(fake: FakeStation, station = "top", sharedWith: string[] = []) {
    const file = flowFile(station, structuredClone(FLOW), sharedWith);
    fake.flows.set(station, file);
    for (const s of sharedWith) {
        const shared = flowFile(s, structuredClone(FLOW), [
            station,
            ...sharedWith.filter((x) => x !== s),
        ]);
        (shared.body as { path: string }).path = flowPath(station);
        fake.flows.set(s, shared);
    }
    fake.run.stations = fake.run.stations.map((s) =>
        s.id === station || sharedWith.includes(s.id) ? { ...s, flow_revision: INITIAL_REV } : s,
    );
}

async function openAsEngineer(page: Page, fake: FakeStation, token = "tok-eng") {
    await page.addInitScript((t) => sessionStorage.setItem("openinspect.token", t), token);
    await page.goto(fake.url());
    return await fake.accept();
}

test("改一项应用、改回去（未写过的发 null，只管最近一次）、改两个节点、放弃、非法数字、实时预览不中断", async ({
    page,
}) => {
    const violations = watchPolicyViolations(page);
    const fake = await FakeStation.start(["top", "side"]);
    try {
        fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
        fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
        setupFlow(fake, "top", ["side"]);
        fake.paramNextSeq.set("top", 36013);
        fake.paramNextSeq.set("side", 35877);

        const { socket } = await openAsEngineer(page, fake);

        // 点开 top 的“调参数”栏：不盖住画面，不列出 needs_stop 和副作用节点，有共用提示与底部说明。
        await page.getByTestId("station-top").getByTestId("live-params-open").click();
        const drawer = page.getByTestId("live-params-drawer");
        await expect(drawer).toBeVisible();
        await expect(drawer.getByTestId("live-params-shared")).toHaveText(
            "工位 side 也用这个流程，会一起改",
        );
        await expect(drawer.getByTestId("live-params-hint")).toHaveText(
            "模型、设备、PLC 地址要先停止运行，到流程页改。",
        );
        await expect(drawer.locator("[data-node]")).toHaveCount(2);
        await expect(drawer.locator('[data-param="model_path"]')).toHaveCount(0);
        await expect(drawer.locator('[data-node="plc"]')).toHaveCount(0);
        await expect(drawer.getByTestId("live-params-apply")).toBeDisabled();

        // 打开栏期间预览图和结果照样更新。
        const img = gradient(320, 240);
        socket.sendJson(cycle("top", 101, "pass"));
        socket.sendBinary(
            encodeImage(
                {
                    station: "top",
                    seq: 101,
                    width: 320,
                    height: 240,
                    channels: 1,
                    source_width: 320,
                    source_height: 240,
                },
                img.render(320, 240),
            ),
        );
        await expect(page.getByTestId("station-top").getByTestId("preview")).toHaveAttribute(
            "data-seq",
            "101",
        );
        await expect(page.getByTestId("station-top").getByTestId("verdict")).toHaveText("OK");

        // 1. 改一项（上限 12.05 -> 12.08）应用，再点“改回去”。
        const upperRow = drawer.locator('[data-node="gauge"] [data-param="upper"]');
        const upperInput = upperRow.locator("input");
        await upperInput.fill("12.08");
        await expect(upperRow).toHaveClass(/modified/);
        await expect(drawer.getByTestId("live-params-changes")).toContainText("上限 12.05 → 12.08");
        await expect(drawer.getByTestId("live-params-apply")).toBeEnabled();
        await drawer.getByTestId("live-params-apply").click();

        await expect(drawer.getByTestId("live-params-applied")).toContainText(
            "从第 36013 件起用新参数",
        );
        expect(fake.flowParamSaves[0]).toEqual({
            station: "top",
            ifMatch: INITIAL_REV,
            changes: [{ node: "gauge", param: "upper", value: 12.08 }],
        });
        const revAfterFirst = (fake.flows.get("top")!.body as { revision: string }).revision;

        // 2. 再改两个节点（含未写过的 advanced 参数 max_detections），验证“改回去”只管最近一次且对未写过的发 null。
        const thrInput = drawer.locator(
            '[data-node="detect"] [data-param="score_threshold"] input',
        );
        await thrInput.fill("0.65");
        const more = drawer.locator('[data-node="detect"] details.param-more');
        await more.locator("summary").click();
        const maxDetInput = more.locator('[data-param="max_detections"] input');
        await maxDetInput.fill("50");
        await expect(drawer.getByTestId("live-params-changes")).toContainText(
            "置信度阈值 0.4 → 0.65",
        );
        await expect(drawer.getByTestId("live-params-changes")).toContainText("最多检出 100 → 50");
        await drawer.getByTestId("live-params-apply").click();
        await expect(drawer.getByTestId("live-params-applied")).toContainText(
            "从第 36014 件起用新参数",
        );
        const revAfterSecond = (fake.flows.get("top")!.body as { revision: string }).revision;
        expect(fake.flowParamSaves[1]).toEqual({
            station: "top",
            ifMatch: revAfterFirst,
            changes: [
                { node: "detect", param: "score_threshold", value: 0.65 },
                { node: "detect", param: "max_detections", value: 50 },
            ],
        });

        // 点“改回去”：带新 revision，且只改回最近一次的两项（max_detections 原来文件里没写，发 null）。
        await drawer.getByTestId("live-params-revert").click();
        await expect(drawer.getByTestId("live-params-applied")).toContainText(
            "从第 36015 件起用新参数",
        );
        await expect(drawer.getByTestId("live-params-revert")).toHaveCount(0);
        expect(fake.flowParamSaves[2]).toEqual({
            station: "top",
            ifMatch: revAfterSecond,
            changes: [
                { node: "detect", param: "score_threshold", value: 0.4 },
                { node: "detect", param: "max_detections", value: null },
            ],
        });
        await expect(upperInput).toHaveValue("12.08");
        await expect(thrInput).toHaveValue("0.4");

        // 3. 非法数字：标红、禁用“应用”；点“放弃”恢复。
        await upperInput.fill("abc");
        await expect(upperRow).toHaveClass(/problem/);
        await expect(upperRow.locator(".param-note")).toHaveText("要填数字");
        await expect(drawer.getByTestId("live-params-apply")).toBeDisabled();
        await drawer.getByTestId("live-params-discard").click();
        await expect(upperInput).toHaveValue("12.08");
        await expect(upperRow).not.toHaveClass(/problem/);

        // 关掉栏释放锁。
        await drawer.getByTestId("live-params-close").click();
        await expect(drawer).toHaveCount(0);
        await expect.poll(() => fake.lockRequests.some((r) => r === "DELETE top")).toBe(true);
        expect(violations).toEqual([]);
    } finally {
        await fake.dispose();
    }
});

test("全部错误情况：stopping、locked、lock_required、锁丢了、revision_mismatch、needs_stop、flow_file_changed、加载错、网络与超时", async ({
    page,
}) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
        fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
        setupFlow(fake, "top", []);

        await openAsEngineer(page, fake);
        await page.getByTestId("station-top").getByTestId("live-params-open").click();
        const drawer = page.getByTestId("live-params-drawer");
        const upperRow = drawer.locator('[data-node="gauge"] [data-param="upper"]');
        const upperInput = upperRow.locator("input");
        const applyBtn = drawer.getByTestId("live-params-apply");
        const errBox = drawer.getByTestId("live-params-error");

        await upperInput.fill("12.08");

        // 1. stopping
        fake.paramReplies.push({
            status: 409,
            body: {
                error: { code: "FailedPrecondition", reason: "stopping", message: "stopping" },
            },
        });
        await applyBtn.click();
        await expect(errBox).toContainText("正在停止运行，停完再应用。");
        await expect(upperInput).toHaveValue("12.08");

        // 2. locked
        fake.paramReplies.push({
            status: 409,
            body: {
                error: { code: "FailedPrecondition", reason: "locked", message: "locked" },
                lock: { user: "zhang" },
            },
        });
        await applyBtn.click();
        await expect(errBox).toContainText("zhang 正在改这个流程，等改完再来。");
        await expect(upperInput).toHaveValue("12.08");

        // 3. lock_required
        fake.paramReplies.push({
            status: 409,
            body: {
                error: { code: "FailedPrecondition", reason: "lock_required", message: "lock" },
            },
        });
        await applyBtn.click();
        await expect(errBox).toContainText("锁过期了，或者被管理员解开了。重新锁上再应用。");

        // 4. revision_mismatch
        fake.paramReplies.push({
            status: 412,
            body: {
                error: {
                    code: "FailedPrecondition",
                    reason: "revision_mismatch",
                    message: "changed",
                },
            },
        });
        await applyBtn.click();
        await expect(errBox).toContainText("别人改过这个流程，重新读一遍再改。");

        // 5. needs_stop
        fake.paramReplies.push({
            status: 409,
            body: {
                error: {
                    code: "FailedPrecondition",
                    reason: "needs_stop",
                    message: "needs stop",
                    node: "gauge",
                    param: "upper",
                },
            },
        });
        await applyBtn.click();
        await expect(errBox).toContainText("这个参数要先停止运行才能改。");

        // 6. flow_file_changed（应用时返回）
        fake.paramReplies.push({
            status: 409,
            body: {
                error: {
                    code: "FailedPrecondition",
                    reason: "flow_file_changed",
                    message: "changed after start",
                },
            },
        });
        await applyBtn.click();
        await expect(errBox).toContainText(
            "流程文件在开始运行以后改过，停止再开始运行才能在这里改。",
        );

        // 7. 带 node 和 param 的加载错误：标红该项，下面放服务给的原文。
        fake.paramReplies.push({
            status: 400,
            body: {
                error: {
                    code: "InvalidArgument",
                    reason: "",
                    message: 'node "gauge": upper must be >= lower',
                    node: "gauge",
                    param: "upper",
                },
            },
        });
        await applyBtn.click();
        await expect(upperRow).toHaveClass(/problem/);
        await expect(upperRow.getByTestId("param-server-error")).toHaveText(
            'node "gauge": upper must be >= lower',
        );
        await expect(upperInput).toHaveValue("12.08");

        // 8. 网络断开（status 0）：写明“不知道有没有改成”，重读一遍流程，不自动重发。
        const readsBefore = fake.flowReads;
        const savesBefore = fake.flowParamSaves.length;
        await page.route("**/api/v1/stations/top/flow/params", (route) => route.abort("failed"), {
            times: 1,
        });
        await applyBtn.click();
        await expect(errBox).toContainText("不知道有没有改成");
        await expect.poll(() => fake.flowReads).toBe(readsBefore + 1);
        expect(fake.flowParamSaves.length).toBe(savesBefore);
        await expect(upperInput).toHaveValue("12.08");

        // 9. 请求超时（504）：同样写明“不知道有没有改成”，重读一遍，不自动重发。
        const readsBefore504 = fake.flowReads;
        const savesBefore504 = fake.flowParamSaves.length;
        fake.paramReplies.push({
            status: 504,
            body: { error: { code: "DeadlineExceeded", reason: "", message: "timeout" } },
        });
        await applyBtn.click();
        await expect(errBox).toContainText("不知道有没有改成");
        await expect.poll(() => fake.flowReads).toBe(readsBefore504 + 1);
        expect(fake.flowParamSaves.length).toBe(savesBefore504 + 1);

        // 10. WebSocket 推锁丢失：变为只读，提示重新锁上，改动留着，点“重新锁上”后恢复可应用。
        fake.releaseFlowLock("top");
        await expect(drawer.getByTestId("live-params-lock-status")).toContainText(
            "锁过期了，或者被管理员解开了。重新锁上再应用。",
        );
        await expect(upperInput).toBeDisabled();
        await expect(upperInput).toHaveValue("12.08");
        await drawer.getByTestId("live-params-relock").click();
        await expect(upperInput).toBeEnabled();
        await expect(applyBtn).toBeEnabled();
    } finally {
        await fake.dispose();
    }
});

test("别人锁着、操作员看不到按钮、打开时 flow_revision 不一致、外部 config_changed、无参数流程、停机时保存", async ({
    page,
}) => {
    const fake = await FakeStation.start(["top", "empty"]);
    try {
        fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
        fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
        setupFlow(fake, "top", []);
        fake.flows.set(
            "empty",
            flowFile("empty", {
                format: "openinspect.flow",
                version: 1,
                inputs: [{ name: "image", type: "Image" }],
                nodes: [
                    { id: "plc", op: "io.modbus_tcp", inputs: {}, params: { host: "1.2.3.4" } },
                ],
            }),
        );

        // 1. 操作员（本机未登录默认 viewer）看不到“调参数”按钮。
        await page.goto(fake.url());
        await fake.accept();
        await expect(page.getByTestId("station-top")).toBeVisible();
        await expect(page.getByTestId("live-params-open")).toHaveCount(0);

        // 2. 工程师登录：别人锁着 top 时打开，写明 holder 且只读。
        fake.lockFlowAsOther("top", "zhang");
        await openAsEngineer(page, fake);
        await page.getByTestId("station-top").getByTestId("live-params-open").click();
        const drawer = page.getByTestId("live-params-drawer");
        await expect(drawer.getByTestId("live-params-lock-status")).toContainText(
            "zhang 正在改这个流程，等改完再来。",
        );
        await expect(drawer.locator('[data-param="upper"] input')).toBeDisabled();

        // 切到无运行中可改参数的工位 empty：按钮同样显示，点开写明原因。
        await page.getByTestId("station-empty").getByTestId("live-params-open").click();
        await expect(drawer.getByTestId("live-params-empty")).toContainText(
            "没有可以在运行中改的参数",
        );

        // 3. 释放 zhang 的锁，并让 top 的 flow_revision 与文件版本不同：一打开就提示停止再开始。
        fake.releaseFlowLock("top");
        fake.run.stations = fake.run.stations.map((s) =>
            s.id === "top" ? { ...s, flow_revision: "rev-old" } : s,
        );
        await openAsEngineer(page, fake);
        await page.getByTestId("station-top").getByTestId("live-params-open").click();
        await expect(drawer.getByTestId("live-params-stale-run")).toContainText(
            "流程文件在开始运行以后改过，要停止再开始才能在这里改",
        );
        await expect(drawer.getByTestId("live-params-apply")).toBeDisabled();

        // 4. 切回停机状态（flow_revision 为 null）：外部 config_changed 无改动时自动重读，有改动时提示不丢改动，应用后写“存好了”。
        fake.setRunState("stopped");
        await expect(drawer.getByTestId("live-params-stale-run")).toHaveCount(0);
        const upperInput = drawer.locator('[data-node="gauge"] [data-param="upper"] input');
        await expect(upperInput).toBeEnabled();

        // 无改动时收到别人改流程的 config_changed：自动重读成新值 12.22。
        const nextFlow1 = structuredClone(FLOW);
        (nextFlow1.nodes[1]!.params as Record<string, unknown>).upper = 12.22;
        fake.changeFlowAsOther("top", nextFlow1, "zhang");
        await expect(upperInput).toHaveValue("12.22");
        await expect(drawer.getByTestId("live-params-external-change")).toHaveCount(0);

        // 有未应用改动时收到别人改流程的 config_changed：提示“zhang 改过这个流程”，不丢掉用户的 12.33。
        await upperInput.fill("12.33");
        const nextFlow2 = structuredClone(FLOW);
        (nextFlow2.nodes[1]!.params as Record<string, unknown>).upper = 12.44;
        fake.changeFlowAsOther("top", nextFlow2, "zhang");
        await expect(drawer.getByTestId("live-params-external-change")).toContainText(
            "zhang 改过这个流程",
        );
        await expect(upperInput).toHaveValue("12.33");

        // 点“重新读取”拿到 12.44，再改成 12.55 应用：停机时提示“存好了，下次开始运行时用”。
        await drawer
            .getByTestId("live-params-external-change")
            .getByRole("button", { name: "重新读取" })
            .click();
        await expect(upperInput).toHaveValue("12.44");
        await upperInput.fill("12.55");
        await drawer.getByTestId("live-params-apply").click();
        await expect(drawer.getByTestId("live-params-applied")).toContainText(
            "存好了，下次开始运行时用",
        );
        await expect(drawer.getByTestId("live-params-revert")).toBeVisible();
    } finally {
        await fake.dispose();
    }
});

test("锁丢了以后别人在运行中改了参数：说谁改过，不叫人停止运行；没有改动时直接换成新的", async ({
    page,
}) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
        fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
        setupFlow(fake, "top", []);
        await openAsEngineer(page, fake);
        await page.getByTestId("station-top").getByTestId("live-params-open").click();
        const drawer = page.getByTestId("live-params-drawer");
        const upperInput = drawer.locator('[data-node="gauge"] [data-param="upper"] input');
        // 只要出现过“要停止再开始”，哪怕只闪一下，也记下来。
        await page.evaluate(() => {
            const seen = { stale: false };
            (window as unknown as { seen: typeof seen }).seen = seen;
            new MutationObserver(() => {
                if (document.querySelector('[data-testid="live-params-stale-run"]') !== null) {
                    seen.stale = true;
                }
            }).observe(document.body, { childList: true, subtree: true });
        });
        const upperAs = (value: number) => {
            const flow = structuredClone(FLOW);
            (flow.nodes[1]!.params as Record<string, unknown>).upper = value;
            return flow;
        };

        await expect(upperInput).toBeEnabled();
        fake.releaseFlowLock("top");
        await expect(upperInput).toBeDisabled();
        fake.applyParamsAsOther("top", upperAs(12.22), "zhang");
        await expect(upperInput).toHaveValue("12.22");

        await drawer.getByTestId("live-params-relock").click();
        await expect(upperInput).toBeEnabled();
        await upperInput.fill("12.33");
        fake.releaseFlowLock("top");
        fake.applyParamsAsOther("top", upperAs(12.44), "zhang");
        await expect(drawer.getByTestId("live-params-external-change")).toContainText(
            "zhang 改过这个流程",
        );
        await expect(upperInput).toHaveValue("12.33");
        await expect(drawer.getByTestId("live-params-stale-run")).toHaveCount(0);
        expect(
            await page.evaluate(
                () => (window as unknown as { seen: { stale: boolean } }).seen.stale,
            ),
        ).toBe(false);
    } finally {
        await fake.dispose();
    }
});

test("填到一半不对、按 Esc 都回到原来的值；应用超时以后不再给上一次的“改回去”", async ({
    page,
}) => {
    const fake = await FakeStation.start(["top"]);
    try {
        fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
        fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
        setupFlow(fake, "top", []);
        await openAsEngineer(page, fake);
        await page.getByTestId("station-top").getByTestId("live-params-open").click();
        const drawer = page.getByTestId("live-params-drawer");
        const upperInput = drawer.locator('[data-node="gauge"] [data-param="upper"] input');
        const changes = drawer.getByTestId("live-params-changes");
        const applyBtn = drawer.getByTestId("live-params-apply");
        await expect(upperInput).toBeEnabled();

        // 一个个删：删到只剩“1”时是合法的数字，删空以后清单里不能留着它。
        await upperInput.press("End");
        for (let i = 0; i < 4; i++) await upperInput.press("Backspace");
        await expect(changes).toContainText("上限 12.05 → 1");
        await upperInput.press("Backspace");
        await expect(upperInput).toHaveValue("");
        await expect(changes).toHaveCount(0);
        await expect(applyBtn).toBeDisabled();
        await upperInput.press("Escape");
        await expect(upperInput).toHaveValue("12.05");
        await expect(applyBtn).toBeDisabled();

        // 先填好一个（回车），接着改的时候按 Esc 回到填好的那个。
        await upperInput.fill("12.08");
        await upperInput.press("Enter");
        await upperInput.fill("12.5");
        await expect(changes).toContainText("上限 12.05 → 12.5");
        await upperInput.press("Escape");
        await expect(upperInput).toHaveValue("12.08");
        await expect(changes).toContainText("上限 12.05 → 12.08");

        await applyBtn.click();
        await expect(drawer.getByTestId("live-params-revert")).toBeVisible();
        await upperInput.fill("12.1");
        await page.route("**/api/v1/stations/top/flow/params", (route) => route.abort("failed"), {
            times: 1,
        });
        await applyBtn.click();
        await expect(drawer.getByTestId("live-params-error")).toContainText("不知道有没有改成");
        await drawer.getByTestId("live-params-discard").click();
        await expect(upperInput).toHaveValue("12.08");
        await expect(drawer.getByTestId("live-params-revert")).toHaveCount(0);
    } finally {
        await fake.dispose();
    }
});

test("有没应用的改动时，关掉、换工位、离开运行页、退出登录都先问；正在应用时不能关", async ({
    page,
}) => {
    const fake = await FakeStation.start(["top", "side"]);
    try {
        fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
        fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
        setupFlow(fake, "top", []);
        setupFlow(fake, "side", []);
        await openAsEngineer(page, fake);
        const top = page.getByTestId("station-top").getByTestId("live-params-open");
        const side = page.getByTestId("station-side").getByTestId("live-params-open");
        await top.click();
        const drawer = page.getByTestId("live-params-drawer");
        const upperInput = drawer.locator('[data-node="gauge"] [data-param="upper"] input');
        const dialog = page.getByTestId("confirm-dialog");
        const cancel = dialog.getByRole("button", { name: "取消" });
        const discard = dialog.getByRole("button", { name: "丢掉改动" });

        // 没有改动：不问。
        await expect(upperInput).toBeEnabled();
        await side.click();
        await expect(drawer.locator("h3")).toHaveText("side · 调参数");
        await top.click();
        await expect(drawer.locator("h3")).toHaveText("top · 调参数");

        await expect(upperInput).toBeEnabled();
        await upperInput.fill("12.08");
        await drawer.getByTestId("live-params-close").click();
        await expect(dialog).toContainText("工位 top 有参数改动还没应用，关掉会丢掉这些改动。");
        await cancel.click();
        await expect(upperInput).toHaveValue("12.08");
        await page.getByRole("button", { name: "记录", exact: true }).click();
        await expect(dialog).toContainText("调参数栏里有改动还没应用，离开运行页会丢掉这些改动。");
        await cancel.click();
        await page.getByRole("button", { name: "退出登录" }).click();
        await expect(dialog).toContainText("调参数栏里有改动还没应用，退出登录会丢掉这些改动。");
        await cancel.click();
        await expect(upperInput).toHaveValue("12.08");

        // 正在应用：关不掉，也换不了工位，等结果出来。
        let finish = () => {};
        const waiting = new Promise<void>((resolve) => (finish = resolve));
        await page.route(
            "**/api/v1/stations/top/flow/params",
            async (route) => {
                await waiting;
                await route.continue();
            },
            { times: 1 },
        );
        await drawer.getByTestId("live-params-apply").click();
        await expect(drawer.getByTestId("live-params-close")).toBeDisabled();
        await side.click();
        await expect(drawer.locator("h3")).toHaveText("top · 调参数");
        await expect(dialog).toHaveCount(0);
        finish();
        await expect(drawer.getByTestId("live-params-applied")).toContainText("件起用新参数");
        await expect(drawer.getByTestId("live-params-close")).toBeEnabled();

        await upperInput.fill("12.2");
        await side.click();
        await expect(dialog).toContainText("工位 top 有参数改动还没应用，换工位会丢掉这些改动。");
        await discard.click();
        await expect(dialog).toHaveCount(0);
        await expect(drawer.locator("h3")).toHaveText("side · 调参数");
        await expect(upperInput).toHaveValue("12.05");
        await expect(upperInput).toBeEnabled();
        await drawer.getByTestId("live-params-close").click();
        await expect(drawer).toHaveCount(0);
        await expect(dialog).toHaveCount(0);
    } finally {
        await fake.dispose();
    }
});
