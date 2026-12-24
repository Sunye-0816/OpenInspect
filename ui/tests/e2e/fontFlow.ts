// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 教字模读文字（read.ocr_font）的界面测试共用的：假的算子、一个只有它的流程、字模。

import { expect, type Locator, type Page } from "@playwright/test";
import type { FontGlyph, OperatorInfo, ParamInfo } from "../../src/api/types";
import { FakeStation, flowFile } from "./fakeStation";

function param(p: Partial<ParamInfo> & Pick<ParamInfo, "name" | "label">): ParamInfo {
    return {
        type: "std::string",
        description: p.name,
        default: "",
        unit: "",
        choices: [],
        advanced: false,
        ...p,
    };
}

const READ_FONT: OperatorInfo = {
    name: "read.ocr_font",
    label: "读文字（教字模）",
    version: "0.1.0",
    license: "Apache-2.0",
    summary: "",
    side_effects: false,
    inputs: [{ name: "image", type: "Image", label: "图像" }],
    outputs: [
        { name: "detections", type: "std::vector<Detection>", label: "读到的文字行" },
        { name: "chars", type: "std::vector<Detection>", label: "一个个字" },
        { name: "glyphs", type: "std::string", label: "教字用的字模" },
    ],
    params: [
        param({ name: "font_path", label: "字模文件" }),
        param({ name: "teach", label: "输出字模", type: "bool", default: false, advanced: true }),
        param({ name: "teach_text", label: "图上的内容", advanced: true }),
    ],
};

export const FONT_FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [{ id: "read", op: "read.ocr_font", inputs: { image: "input.image" }, params: {} }],
    outputs: ["read.detections"],
};

// 一个字模：小图中间一条竖线，粗细随便定。
export function glyph(char: string, thick = 4): FontGlyph {
    const row = "0".repeat(8) + "f".repeat(thick) + "0".repeat(12 - thick);
    return { char, pixels: Array<string>(28).fill(row), aspect: 0.5, top: 0, bottom: 1 };
}

export async function startFontStation(): Promise<FakeStation> {
    const fake = await FakeStation.start(["top"]);
    fake.registry = { operators: [READ_FONT], backends: [], camera_drivers: [] };
    fake.flows.set("top", flowFile("top", FONT_FLOW));
    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
    return fake;
}

// 打开流程，锁上，选中读文字的节点；返回参数面板。
export async function openReadNode(page: Page, fake: FakeStation): Promise<Locator> {
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toContainText("这个流程锁在你手里");
    const panel = page.getByTestId("param-panel");
    // 开始改时画布重新挂载，点到出参数面板为止。
    await expect(async () => {
        await page.getByTestId("rf__node-read").click({ timeout: 1000 });
        await expect(panel.getByTestId("font-picker")).toBeVisible({ timeout: 500 });
    }).toPass();
    return panel;
}
