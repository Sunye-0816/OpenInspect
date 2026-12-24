// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程里选模型：下拉框只列任务对得上的模型，选中后写相对流程文件所在目录的路径，建议阈值点一下填进去；
// 仅测试、任务不对、用不了的模型有说明；手写路径照旧能用；没有模型库里的模型时照旧显示路径。用假服务。

import { expect, type Locator, type Page, test } from "@playwright/test";
import type { ModelInfo, OperatorInfo, ParamInfo } from "../../src/api/types";
import { FakeStation, flowFile } from "./fakeStation";

function param(p: Partial<ParamInfo> & Pick<ParamInfo, "name" | "label" | "type">): ParamInfo {
    return {
        description: p.name,
        default: "",
        unit: "",
        choices: [],
        advanced: false,
        ...p,
    };
}

const DETECT: OperatorInfo = {
    name: "detect.rf_detr",
    label: "目标检测（RF-DETR）",
    version: "1.0.0",
    license: "Apache-2.0",
    summary: "",
    side_effects: false,
    inputs: [{ name: "image", type: "Image", label: "图像" }],
    outputs: [],
    params: [
        param({ name: "model_path", label: "模型文件", type: "std::string" }),
        param({
            name: "score_threshold",
            label: "置信度阈值",
            type: "double",
            default: 0.5,
            min: 0,
            max: 1,
        }),
    ],
};

const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [
        {
            id: "find",
            op: "detect.rf_detr",
            inputs: { image: "input.image" },
            params: { model_path: "old/model.onnx" },
        },
    ],
};

function model(name: string, task: string, more: Partial<ModelInfo> = {}): ModelInfo {
    return {
        name,
        path: `D:/OpenInspect/一号线/models/${name}/model.onnx`,
        meta: {
            name,
            task,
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
        time: "2026-12-24T12:30:00.000+08:00",
        used_by: [],
        ...more,
    };
}

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await FakeStation.start(["top"]);
    fake.registry = { operators: [DETECT], backends: [], camera_drivers: [] };
    fake.flows.set("top", flowFile("top", FLOW));
    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
    fake.models = [
        model("孔检测-第3版", "detect", { suggested_threshold: 0.4300000071525574 }),
        model("划痕分割", "segment"),
        model("rf-detr-nano-coco", "detect", { evaluation_only: true }),
        model("拷坏了的", "detect", {
            meta: null,
            problem: { code: "missing_file", message: "model.json is missing" },
        }),
    ];
});

test.afterEach(async () => {
    await fake.dispose();
});

async function openNode(page: Page): Promise<Locator> {
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toContainText("这个流程锁在你手里");
    // 开始改时画布重新挂载，点到出参数面板为止。
    const panel = page.getByTestId("param-panel");
    await expect(async () => {
        await page.getByTestId("rf__node-find").click({ timeout: 1000 });
        await expect(panel.getByTestId("model-picker")).toBeVisible({ timeout: 500 });
    }).toPass();
    return panel;
}

test("选模型写相对路径，建议阈值点一下填进去，能撤销", async ({ page }, testInfo) => {
    const panel = await openNode(page);
    const select = panel.getByLabel("从模型库选");
    const path = panel.getByLabel("模型文件", { exact: true });
    await expect(path).toHaveValue("old/model.onnx");
    await expect(select.locator("option")).toHaveText([
        "从模型库选…",
        "孔检测-第3版",
        "rf-detr-nano-coco（仅测试）",
    ]);

    await select.selectOption("孔检测-第3版");
    await expect(path).toHaveValue("../models/孔检测-第3版/model.onnx");
    // 模型里存的是单精度数：显示四舍五入，填进去的不变。
    await expect(panel.locator(".model-threshold")).toContainText(/^建议阈值 0\.43填进去$/);
    await panel.getByRole("button", { name: "填进去" }).click();
    await expect(panel.getByLabel("置信度阈值")).toHaveValue("0.4300000071525574");
    await expect(panel.getByRole("button", { name: "已填" })).toBeDisabled();
    await page.screenshot({ path: testInfo.outputPath("model-picker.png") });

    await select.selectOption("rf-detr-nano-coco");
    await expect(panel).toContainText("仅测试：不能用在交付的产品上。");
    await expect(panel.locator(".model-threshold")).toBeHidden();
    await page.getByRole("button", { name: "撤销" }).click();
    await expect(select).toHaveValue("孔检测-第3版");
});

test("手写路径认出是哪个模型；任务不对、用不了时说明", async ({ page }) => {
    const panel = await openNode(page);
    const select = panel.getByLabel("从模型库选");
    const path = panel.getByLabel("模型文件", { exact: true });
    const write = async (text: string) => {
        await path.fill(text);
        await path.press("Enter");
    };
    await write("D:\\OpenInspect\\一号线\\models\\划痕分割\\model.onnx");
    await expect(select).toHaveValue("划痕分割");
    await expect(panel).toContainText("这是分割模型，这里要检测模型。");
    await write("../models/拷坏了的/model.onnx");
    await expect(panel).toContainText("这个模型用不了：目录里缺文件（model.json is missing）");
    await write("别处/model.onnx");
    await expect(select).toHaveValue("");
    await expect(panel.getByTestId("model-picker").locator(".error")).toHaveCount(0);

    // 模型库里来了新模型，下拉框跟着更新。
    fake.models = [...fake.models, model("新来的", "detect")];
    fake.changeStationFile();
    await expect(select.locator("option", { hasText: "新来的" })).toHaveCount(1);
});
