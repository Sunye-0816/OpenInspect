// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 参数面板：按算子声明的参数生成开关、整数、小数、下拉框、路径、文字，显示单位和范围，超出范围、填得不对时
// 标红；改了写进流程、能撤销；恢复默认值；advanced 的收在“更多参数”里；文件里有算子没有的参数时说明；
// 流程输入、插件没加载、没有参数、选了多个时的说明；加节点后显示它的参数；锁丢了改不了。用假服务。

import { expect, type Locator, type Page, test } from "@playwright/test";
import type { OperatorInfo, ParamInfo, PortInfo } from "../../src/api/types";
import { FakeStation, flowFile } from "./fakeStation";
import { watchPolicyViolations } from "./pages";

function port(name: string, type: string, label: string): PortInfo {
    return { name, type, label };
}

function param(p: Partial<ParamInfo> & Pick<ParamInfo, "name" | "label" | "type">): ParamInfo {
    return {
        description: `${p.name} for UI tests`,
        default: "",
        unit: "",
        choices: [],
        advanced: false,
        ...p,
    };
}

const OPERATORS: OperatorInfo[] = [
    {
        name: "measure.caliper",
        label: "卡尺测量",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "Caliper for UI tests",
        side_effects: false,
        inputs: [port("image", "Image", "图像")],
        outputs: [port("measurements", "std::vector<Measurement>", "测量值")],
        params: [
            param({
                name: "length",
                label: "长度",
                description: "Caliper length along search direction (px)",
                type: "double",
                default: 100,
                min: 3,
                max: 100000,
                unit: "px",
            }),
            param({
                name: "polarity",
                label: "极性",
                type: "std::string",
                default: "any",
                choices: [
                    { value: "dark_to_light", label: "暗到亮" },
                    { value: "light_to_dark", label: "亮到暗" },
                    { value: "any", label: "都可以" },
                ],
            }),
            param({
                name: "max_edges",
                label: "最多边数",
                type: "std::int64_t",
                default: 1,
                min: 1,
                max: 16,
            }),
            param({ name: "subpixel", label: "亚像素", type: "bool", default: true }),
            param({ name: "template_path", label: "模板图", type: "std::string" }),
            param({ name: "note", label: "", type: "std::string" }),
            param({
                name: "sigma",
                label: "平滑",
                type: "double",
                default: 1.5,
                min: 0.3,
                max: 20,
                unit: "px",
                advanced: true,
            }),
        ],
    },
    {
        name: "judge.range",
        label: "范围判定",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "Range check for UI tests",
        side_effects: false,
        inputs: [port("values", "std::vector<Measurement>", "测量值")],
        outputs: [port("ok", "bool", "合格")],
        params: [],
    },
    {
        name: "read.code",
        label: "读码",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "Code reader for UI tests",
        side_effects: false,
        inputs: [port("image", "Image", "图像")],
        outputs: [port("text", "std::string", "内容")],
        params: [],
    },
];

// caliper 的 sigma 超出范围、legacy 是算子没有的参数；ghost 的插件没加载。
const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [
        {
            id: "caliper",
            op: "measure.caliper",
            inputs: { image: "input.image" },
            params: { length: 250, sigma: 50, legacy: 1 },
        },
        { id: "ghost", op: "ghost.op", inputs: {} },
    ],
};

const UNSAVED = "正在改：有改动还没保存。这个流程锁在你手里，别人这时不能改。";
const CLEAN = "正在改：这个流程锁在你手里，别人这时不能改。";

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await FakeStation.start(["top"]);
    fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
    fake.flows.set("top", flowFile("top", FLOW));
    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
});

test.afterEach(async () => {
    await fake.dispose();
});

function node(page: Page, id: string): Locator {
    return page.getByTestId(`rf__node-${id}`);
}

async function startEditing(page: Page) {
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await expect(node(page, "caliper")).toBeVisible();
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);
    // 开始改时画布重新挂载、适应窗口：等节点不再动。
    let last = "";
    await expect(async () => {
        const now = JSON.stringify(await node(page, "caliper").boundingBox());
        const same = now === last;
        last = now;
        expect(same).toBe(true);
    }).toPass({ intervals: [100] });
}

async function select(page: Page, id: string) {
    await node(page, id).locator(".flow-node-head").click();
}

test("参数面板按参数说明生成；改了写进流程，能撤销；恢复默认值", async ({ page }) => {
    const violations = watchPolicyViolations(page);
    await startEditing(page);
    const panel = page.getByTestId("param-panel");
    await expect(panel).toHaveText("点一个节点，在这里看、改它的参数。");
    await select(page, "caliper");
    await expect(panel.locator("h3")).toHaveText("卡尺测量");
    await expect(panel.getByLabel("节点 ID")).toHaveValue("caliper");
    const row = (name: string) => panel.locator(`[data-param="${name}"]`);
    const reset = (name: string) => row(name).getByRole("button", { name: "默认" });

    // 常用的按声明的顺序；没有中文名的显示参数名；advanced 的收在“更多参数”里，里面有超出范围的，所以展开了。
    await expect(panel.locator(".param-list").first().locator(".param-label")).toHaveText([
        "长度",
        "极性",
        "最多边数",
        "亚像素",
        "模板图",
        "note",
    ]);
    await expect(panel.locator("details.param-more summary")).toHaveText("更多参数（1）");
    await expect(panel.locator("details.param-more")).toHaveAttribute("open", "");
    await expect(row("sigma")).toHaveClass(/problem/);
    await expect(row("sigma").locator(".param-note")).toHaveText("超出范围 0.3 ~ 20");

    // 文件里的值、默认值、单位、范围、说明。
    await expect(row("length")).toHaveAttribute(
        "title",
        "Caliper length along search direction (px)",
    );
    await expect(row("length").locator("input")).toHaveValue("250");
    await expect(row("length").locator(".param-unit")).toHaveText("px");
    await expect(row("length").locator(".param-note")).toHaveText("范围 3 ~ 100000");
    await expect(reset("length")).toBeEnabled();
    await expect(row("max_edges").locator("input")).toHaveValue("1");
    await expect(reset("max_edges")).toBeDisabled();
    await expect(row("polarity").locator("select")).toHaveValue("any");
    await expect(row("polarity").locator("option")).toHaveText(["暗到亮", "亮到暗", "都可以"]);
    await expect(row("subpixel").locator("input")).toBeChecked();
    const path = row("template_path").locator("input");
    await expect(path).toHaveAttribute("placeholder", "相对流程文件所在的目录");
    await expect(row("template_path").locator(".param-note")).toHaveText(
        "相对路径按流程文件所在的目录算",
    );

    // 算子没有的参数：说明，能删掉。
    const unknown = page.getByTestId("param-unknown");
    await expect(unknown).toContainText("文件里有算子没有的参数：legacy。服务加载流程时会报错");
    await unknown.getByRole("button", { name: "删掉 legacy" }).click();
    await expect(unknown).toHaveCount(0);
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);

    // 数字：回车或者离开输入框才写；不是数字时标红、不写；超出范围照样写，标红。
    const length = row("length").locator("input");
    await length.fill("abc");
    await length.press("Enter");
    await expect(row("length").locator(".param-note")).toHaveText("要填数字");
    await expect(row("length")).toHaveClass(/problem/);
    await length.fill("2");
    await length.press("Enter");
    await expect(row("length").locator(".param-note")).toHaveText("超出范围 3 ~ 100000");
    await length.fill("300");
    await length.blur();
    await expect(row("length")).not.toHaveClass(/problem/);
    // 整数。
    const edges = row("max_edges").locator("input");
    await edges.fill("2.5");
    await edges.press("Enter");
    await expect(row("max_edges").locator(".param-note")).toHaveText("要填整数");
    await edges.fill("4");
    await edges.press("Enter");
    await expect(reset("max_edges")).toBeEnabled();
    // 下拉框、开关一改就写；路径、文字回车写。
    await row("polarity").locator("select").selectOption("light_to_dark");
    await expect(reset("polarity")).toBeEnabled();
    await row("subpixel").locator("input").uncheck();
    await expect(reset("subpixel")).toBeEnabled();
    await path.fill("模板/a.png");
    await path.press("Enter");
    await expect(reset("template_path")).toBeEnabled();

    // 恢复默认值：从文件里删掉，显示默认值。
    await reset("subpixel").click();
    await expect(row("subpixel").locator("input")).toBeChecked();
    await expect(reset("subpixel")).toBeDisabled();
    await reset("sigma").click();
    await expect(row("sigma").locator("input")).toHaveValue("1.5");
    await expect(row("sigma")).not.toHaveClass(/problem/);

    // 选别的再选回来，值还在。
    await select(page, "ghost");
    await expect(panel).toContainText("插件没加载，不知道有哪些参数。");
    await select(page, "caliper");
    await expect(row("length").locator("input")).toHaveValue("300");
    await expect(row("max_edges").locator("input")).toHaveValue("4");
    await expect(row("template_path").locator("input")).toHaveValue("模板/a.png");

    // 撤销：一步一步回去（焦点不在输入框里时）。
    await page.keyboard.press("Control+z");
    await expect(row("sigma").locator("input")).toHaveValue("50");
    await page.keyboard.press("Control+z");
    await expect(row("subpixel").locator("input")).not.toBeChecked();
    await page.keyboard.press("Control+z");
    await expect(path).toHaveValue("");
    await page.keyboard.press("Control+z");
    await page.keyboard.press("Control+z");
    await page.keyboard.press("Control+z");
    await expect(row("polarity").locator("select")).toHaveValue("any");
    await expect(row("subpixel").locator("input")).toBeChecked();
    await expect(row("max_edges").locator("input")).toHaveValue("1");
    await expect(row("length").locator("input")).toHaveValue("300");
    await page.keyboard.press("Control+z");
    await page.keyboard.press("Control+z");
    await expect(row("length").locator("input")).toHaveValue("250");
    await expect(unknown).toHaveCount(0);
    await page.keyboard.press("Control+z");
    await expect(unknown).toContainText("legacy");
    await expect(page.getByTestId("flow-lock-status")).toHaveText(CLEAN);
    expect(violations).toEqual([]);
});

test("流程输入、插件没加载、没有参数、选了多个时的说明；加节点后显示它的参数；锁丢了改不了", async ({
    page,
}) => {
    await startEditing(page);
    const panel = page.getByTestId("param-panel");
    await select(page, "input.image");
    await expect(panel).toContainText("流程输入对应工位的相机，没有参数。");
    // 流程输入的名字对应工位的相机，不能改。
    await expect(panel.locator(".param-node-id")).toHaveText("image");
    await expect(panel.getByLabel("节点 ID")).toHaveCount(0);
    await select(page, "ghost");
    await expect(panel.locator("h3")).toHaveText("ghost.op");
    await expect(panel).toContainText("插件没加载，不知道有哪些参数。");

    // 加节点后选中它，显示它的参数。
    await page.getByTestId("flow-palette").locator('[data-op="judge.range"]').click();
    await expect(node(page, "range").locator(".flow-node")).toHaveClass(/selected/);
    await expect(node(page, "ghost").locator(".flow-node")).not.toHaveClass(/selected/);
    await expect(panel.locator("h3")).toHaveText("范围判定");
    await expect(panel).toContainText("这个算子没有参数。");

    // 选了多个。
    await node(page, "caliper")
        .locator(".flow-node-head")
        .click({ modifiers: ["ControlOrMeta"] });
    await expect(panel).toHaveText("选了 2 个节点，只选一个才能改参数。");
    // 再按着 Ctrl 点一下取消选中，剩下的一个显示参数；删掉它。
    await node(page, "caliper")
        .locator(".flow-node-head")
        .click({ modifiers: ["ControlOrMeta"] });
    await expect(panel.locator("h3")).toHaveText("范围判定");
    await page.keyboard.press("Delete");
    await expect(node(page, "range")).toHaveCount(0);
    await expect(panel).toHaveText("点一个节点，在这里看、改它的参数。");

    // 锁丢了：还看得到参数，改不了。
    await select(page, "caliper");
    const length = panel.locator('[data-param="length"] input');
    await expect(length).toBeEnabled();
    fake.releaseFlowLock("top");
    await expect(page.getByTestId("flow-relock")).toBeVisible();
    await expect(length).toBeDisabled();
    await expect(
        panel.locator('[data-param="length"]').getByRole("button", { name: "默认" }),
    ).toBeDisabled();
    await expect(panel.getByLabel("节点 ID")).toBeDisabled();
    await page.getByTestId("flow-relock").click();
    await expect(length).toBeEnabled();
});

test("工件编号取自：选读码的内容，改名跟着改，删掉节点就不取了", async ({ page }) => {
    fake.flows.set(
        "top",
        flowFile("top", {
            format: "openinspect.flow",
            version: 1,
            inputs: [{ name: "image", type: "Image" }],
            nodes: [
                { id: "caliper", op: "measure.caliper", inputs: { image: "input.image" } },
                { id: "code", op: "read.code", inputs: { image: "input.image" } },
            ],
        }),
    );
    await startEditing(page);
    const panel = page.getByTestId("param-panel");
    const from = panel.getByLabel("工件编号取自");
    await expect(page.getByRole("heading", { name: "读码、读文字" })).toBeVisible();
    // 没选节点时显示；选了没有文字输出的节点不显示。
    await expect(from).toHaveValue("");
    await expect(from.locator("option")).toHaveText(["不从图上读", "读码 code：内容"]);
    await select(page, "caliper");
    await expect(from).toHaveCount(0);

    await select(page, "code");
    await from.selectOption("code.text");
    await expect(page.getByTestId("flow-lock-status")).toHaveText(UNSAVED);
    const id = panel.getByLabel("节点 ID");
    await id.fill("sn");
    await id.press("Enter");
    await expect(from).toHaveValue("sn.text");
    await expect(from.locator("option")).toHaveText(["不从图上读", "读码 sn：内容"]);

    fake.setRunState("stopped");
    await expect(page.getByTestId("flow-save")).toBeEnabled();
    await page.keyboard.press("Control+s");
    await expect.poll(() => fake.flowSaves.length).toBe(1);
    expect(fake.flowSaves[0]?.content).toMatchObject({ part_id_from: "sn.text" });

    await select(page, "sn");
    await page.keyboard.press("Delete");
    await expect(node(page, "sn")).toHaveCount(0);
    await expect(from).toHaveCount(0);
    await page.keyboard.press("Control+z");
    await expect(node(page, "sn")).toBeVisible();
    await select(page, "sn");
    await expect(from).toHaveValue("sn.text");
});
