// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 教字模：没有图时先请人选图，选好就打开对话框；写上图上的内容，每个字对上，改几个、去掉几个，存成新的字模文件，
// 节点指过去再试跑一次；加进已有的文件时别人刚好也改过，不盖掉别人的；试跑占着时等一会儿。用假服务。

import { expect, type Page, test } from "@playwright/test";
import type { TryRequest } from "../../src/api/types";
import { type FakeStation, flowFile, tryResult } from "./fakeStation";
import { FONT_FLOW, glyph, openReadNode, startFontStation } from "./fontFlow";

const IMAGE = { width: 640, height: 480, channels: 1 };

let fake: FakeStation;

test.beforeEach(async () => {
    fake = await startFontStation();
    fake.run = { ...fake.run, state: "stopped" };
    // 图上是两行：LOT 和 26。写的内容对得上时照着标，对不上时都没认出来。
    fake.tryReply = (_station, body) => ({ status: 200, body: read(body, ["LOT", "26"]) });
});

test.afterEach(async () => {
    await fake.dispose();
});

function paramsOf(body: TryRequest): Record<string, unknown> {
    const { nodes } = body.content as { nodes: { id: string; params?: Record<string, unknown> }[] };
    return nodes.find((n) => n.id === "read")?.params ?? {};
}

function read(body: TryRequest, onImage: string[]) {
    const params = paramsOf(body);
    const written = String(params.teach_text ?? "").split("\n");
    const lines = onImage.map((line, i) =>
        written.length === onImage.length && written[i]?.length === line.length
            ? written[i]
            : "?".repeat(line.length),
    );
    const box = (x: number, y: number, width: number) => ({
        kind: "rotated_rect",
        cx: x,
        cy: y,
        width,
        height: 30,
        angle_deg: 0,
    });
    const detection = (name: string, text: string, where: object) => ({
        class_id: 0,
        class_name: name,
        confidence: 1,
        box: where,
        text,
    });
    const detections = lines.map((l, i) => detection("text", l, box(220, 200 + 50 * i, 100)));
    const chars = lines.flatMap((l, i) =>
        [...l].map((c, j) => detection("char", c, box(200 + 25 * j, 200 + 50 * i, 20))),
    );
    return tryResult(body, IMAGE, {
        read: {
            detections: { type: "std::vector<Detection>", value: detections },
            chars: { type: "std::vector<Detection>", value: chars },
            glyphs: {
                type: "std::string",
                value:
                    params.teach === true
                        ? JSON.stringify([...lines.join("")].map((c) => glyph(c)))
                        : "",
            },
        },
    });
}

async function uploadSample(page: Page): Promise<void> {
    await page.getByTestId("try-file").setInputFiles({
        name: "标签.png",
        mimeType: "image/png",
        buffer: Buffer.from([1, 2, 3]),
    });
}

const char = (page: Page, n: number) => page.getByLabel(`第 ${n} 个字是什么`);

test("选图、写内容、改几个字，存成新的字模文件，再试跑一次", async ({ page }, testInfo) => {
    const panel = await openReadNode(page, fake);
    await panel.getByRole("button", { name: "教字模…" }).click();
    await expect(panel).toContainText("先在试跑面板里选一张有这些字的图，没有就传一张");
    await uploadSample(page);
    const dialog = page.getByRole("dialog", { name: "教字模" });
    await expect(dialog).toContainText("用的是试跑面板里选的图：标签.png");
    await expect(page.getByTestId("teach-note")).toContainText("图上分出 2 行、5 个字。");
    await expect(page.getByTestId("teach-image")).toHaveAttribute("data-shapes", "5");
    await expect(dialog.getByRole("button", { name: "存 0 个字" })).toBeDisabled();

    const text = page.getByTestId("teach-text");
    await text.fill("LOT 2");
    await expect(page.getByTestId("teach-note")).toHaveText("写了 1 行，图上只分出 2 行。");
    await text.fill("L O T\n261");
    await expect(page.getByTestId("teach-note")).toHaveText(
        "第 2 行写了 3 个字，图上分出 2 个，对不上。",
    );
    await text.fill("LOT\n26\n");
    await expect(page.getByTestId("teach-note")).toHaveText("图上分出 2 行、5 个字，都对上了。");
    const sent = fake.tryRequests.at(-1)?.body;
    expect(sent && paramsOf(sent)).toEqual({
        font_path: "",
        teach: true,
        teach_text: "LOT\n26",
    });
    await expect(char(page, 2)).toHaveValue("O");

    // 第 2 个其实是零：直接再打一个字就换掉。第 5 个不要。
    await char(page, 2).pressSequentially("0");
    await char(page, 2).press("Enter");
    await expect(char(page, 2)).toHaveValue("0");
    await dialog.getByRole("checkbox").nth(4).uncheck();
    await expect(page.getByTestId("teach-error")).toBeHidden();
    await page.screenshot({ path: testInfo.outputPath("teach-font.png") });

    await dialog.getByRole("button", { name: "存 4 个字" }).click();
    await expect(page.getByTestId("teach-error")).toHaveText("名字还没填");
    fake.putFont("旧的", [glyph("A")]);
    // 换个文件存，再换回来：重新分了字，手工改过的还在。
    for (const target of ["旧的", ""]) {
        await dialog.getByLabel("存到").selectOption(target);
        await expect(page.getByTestId("teach-note")).toHaveText("正在分字…");
        await expect(page.getByTestId("teach-note")).toContainText("都对上了");
        await expect(char(page, 2)).toHaveValue("0");
        await expect(dialog.getByRole("button", { name: "存 4 个字" })).toBeEnabled();
    }
    await dialog.getByLabel("名字").fill("旧的");
    await dialog.getByRole("button", { name: "存 4 个字" }).click();
    await expect(page.getByTestId("teach-error")).toContainText("已经有同名的字模文件");
    await dialog.getByLabel("名字").fill("喷码机");
    const before = fake.tryRequests.length;
    await dialog.getByRole("button", { name: "存 4 个字" }).click();
    await expect(dialog).toBeHidden();

    expect(
        fake.fonts
            .get("喷码机")
            ?.content?.glyphs.map((g) => g.char)
            .join(""),
    ).toBe("L0T2");
    await expect(panel.getByLabel("字模文件", { exact: true })).toHaveValue("../fonts/喷码机.json");
    // 存好以后照节点自己的参数跑一次。
    await expect.poll(() => fake.tryRequests.length).toBe(before + 1);
    const again = fake.tryRequests.at(-1)?.body;
    expect(again && paramsOf(again)).toEqual({ font_path: "../fonts/喷码机.json" });
});

test("加进已有的字模文件：别人刚好也改过，不盖掉别人的", async ({ page }) => {
    fake.putFont(
        "喷码机",
        [..."LLLLL"].map((c) => glyph(c)),
    );
    const flow = structuredClone(FONT_FLOW) as { nodes: { params: object }[] };
    if (flow.nodes[0] !== undefined) {
        flow.nodes[0].params = { font_path: "../fonts/喷码机.json", charset: "0-9" };
    }
    fake.flows.set("top", flowFile("top", flow));
    const panel = await openReadNode(page, fake);
    await panel.getByRole("button", { name: "教字模…" }).click();
    await uploadSample(page);
    const dialog = page.getByRole("dialog", { name: "教字模" });
    await expect(dialog.getByLabel("存到")).toHaveValue("喷码机");
    await page.getByTestId("teach-text").fill("LOT\n26");
    // L 已经有 5 个样子，默认不再存。
    await expect(dialog.getByRole("button", { name: "存 4 个字" })).toBeEnabled();
    await expect(dialog.getByRole("checkbox").first()).not.toBeChecked();
    await expect(dialog).toContainText("存（有5）");
    const sent = fake.tryRequests.at(-1)?.body;
    expect(sent && paramsOf(sent)).toEqual({
        font_path: "D:/OpenInspect/一号线/fonts/喷码机.json",
        teach: true,
        teach_text: "LOT\n26",
    });

    // 界面读过以后、存之前别人又加了一个字。
    await page.route("**/api/v1/fonts/*", async (route) => {
        if (route.request().method() === "PUT" && fake.fontSaves.length === 0) {
            const old = fake.fonts.get("喷码机")?.content?.glyphs ?? [];
            fake.putFont("喷码机", [...old, glyph("X")]);
        }
        await route.continue();
    });
    await dialog.getByRole("button", { name: "存 4 个字" }).click();
    await expect(dialog).toBeHidden();
    expect(fake.fontSaves).toHaveLength(2);
    expect(
        fake.fonts
            .get("喷码机")
            ?.content?.glyphs.map((g) => g.char)
            .join(""),
    ).toBe("LLLLLXOT26");
    // 本来就用着它，流程没有改动。
    await expect(page.getByTestId("flow-undo")).toBeDisabled();
});

test("试跑占着时等一会儿；出错时说明，能再试；取消什么都不留", async ({ page }) => {
    const reply = fake.tryReply;
    let busy = 2;
    fake.tryReply = (station, body) =>
        busy-- > 0
            ? {
                  status: 409,
                  body: { error: { code: "FailedPrecondition", reason: "busy", message: "busy" } },
              }
            : reply(station, body);
    const panel = await openReadNode(page, fake);
    await panel.getByRole("button", { name: "教字模…" }).click();
    await uploadSample(page);
    await expect(page.getByTestId("teach-note")).toContainText("图上分出 2 行、5 个字。");

    fake.tryReply = () => ({
        status: 400,
        body: {
            error: {
                code: "InvalidArgument",
                reason: "",
                message: "node 'read': parameter 'min_height' is out of range",
            },
        },
    });
    await page.getByTestId("teach-text").fill("LOT\n26");
    await expect(page.getByTestId("teach-run-error")).toContainText("min_height");
    fake.tryReply = reply;
    await page.getByRole("button", { name: "再试一次" }).click();
    await expect(page.getByTestId("teach-note")).toContainText("都对上了");

    await page.keyboard.press("Escape");
    await expect(page.getByRole("dialog", { name: "教字模" })).toBeHidden();
    expect(fake.fonts.size).toBe(0);
    await expect(page.getByTestId("flow-undo")).toBeDisabled();
});

test("教字模按读字节点的输入取样图，与试跑面板当前页签无关", async ({ page }) => {
    fake.stationFile = {
        revision: "fedcba9876543210",
        content: {
            version: 2,
            stations: [
                {
                    id: "top",
                    flow: "flows/top.json",
                    cameras: [{ input: "image" }, { input: "side" }],
                },
            ],
        },
    };
    fake.flows.set(
        "top",
        flowFile("top", {
            ...FONT_FLOW,
            inputs: [
                { name: "image", type: "Image" },
                { name: "side", type: "Image" },
            ],
            nodes: [{ ...FONT_FLOW.nodes[0], inputs: { image: "input.side" } }],
        }),
    );
    fake.tryReply = (_station, body) => {
        const result = read(body, ["LOT", "26"]);
        result.nodes[0]!.input = "side";
        return { status: 200, body: result };
    };
    const panel = await openReadNode(page, fake);
    await page.getByTestId("flow-try-toggle").click();
    await uploadSample(page);
    await expect(page.getByLabel("image 样图")).toBeVisible();
    const tabs = page.getByTestId("try-panel");
    await tabs.getByRole("button", { name: "side", exact: true }).click();
    await page
        .getByTestId("try-file")
        .setInputFiles({ name: "侧面.png", mimeType: "image/png", buffer: Buffer.from([4, 5]) });
    await expect(page.getByLabel("side 样图").locator("option:checked")).toHaveText("侧面.png");
    await tabs.getByRole("button", { name: "image", exact: true }).click();
    await panel.getByRole("button", { name: "教字模…" }).click();
    await expect(page.getByTestId("teach-image")).toHaveAttribute("data-shapes", "5");
    expect(fake.tryRequests.at(-1)?.body.image).toEqual({ samples: { image: 1, side: 2 } });
    expect(fake.imageReads).toContain("sample 2 4096");
    expect(fake.imageReads).not.toContain("sample 1 4096");
});
