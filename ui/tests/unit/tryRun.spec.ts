// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 试跑和样图给人看的部分（接口文档 3.11、3.12）。

import { expect, test } from "@playwright/test";
import { toApiError } from "../../src/api/errors";
import type { TryNodeResult } from "../../src/api/types";
import {
    filterTryNodes,
    imageKey,
    MAX_SAMPLE_BYTES,
    nodeResultText,
    outputBrief,
    reuseNodeKeys,
    sampleFileProblem,
    sampleName,
    tryContent,
    tryErrorOf,
    uploadErrorOf,
} from "../../src/flow/tryRun";

const POSE = { x_px: 10, y_px: 20, angle_deg: 0, scale: 1, score: 0.9 };

function measurement(name: string, value: number | null, verdict: string, unit = "mm") {
    return { name, value, unit, lower: 0, upper: 20, verdict };
}

test("输出简要：几何类型写个数，测量写数值和合格，简单类型写值", () => {
    expect(outputBrief({ pose: { type: "Pose2D", value: POSE } })).toBe("1 个位姿");
    expect(outputBrief({ poses: { type: "std::vector<Pose2D>", value: [POSE, POSE] } })).toBe(
        "2 个位姿",
    );
    expect(outputBrief({ found: { type: "std::vector<Detection>", value: [] } })).toBe(
        "0 个检测结果",
    );
    expect(outputBrief({ text: { type: "std::string", value: "LOT-42\n批号 7" } })).toBe(
        "text：LOT-42；批号 7",
    );
    expect(outputBrief({ edges: { type: "std::vector<Line2D>", value: [{}] } })).toBe("1 条直线");
    expect(
        outputBrief({
            measurements: {
                type: "std::vector<Measurement>",
                value: [measurement("宽", 12.034, "pass")],
            },
        }),
    ).toBe("宽 12.034 mm 合格");
    expect(
        outputBrief({
            measurements: {
                type: "std::vector<Measurement>",
                value: [measurement("宽", 25, "fail"), measurement("个数", 3, "unknown", "")],
            },
        }),
    ).toBe("宽 25 mm 超限；个数 3");
    // value 为 null 且 fail（例如卡尺没找到边）：显示“没测到”，不写“超限”。
    expect(
        outputBrief({
            measurements: {
                type: "std::vector<Measurement>",
                value: [measurement("宽度", null, "fail")],
            },
        }),
    ).toBe("宽度 — mm 没测到");
    expect(outputBrief({ anomaly: { type: "AnomalyResult", value: { score: 0.91000002 } } })).toBe(
        "异常分数 0.910",
    );
    expect(outputBrief({ image: { type: "Image", value: { width: 2448, height: 2048 } } })).toBe(
        "图像 2448×2048",
    );
    expect(outputBrief({ ok: { type: "bool", value: true } })).toBe("ok：是");
    expect(outputBrief({ names: { type: "std::vector<std::string>", value: ["a", "b"] } })).toBe(
        "names 2 项",
    );
    expect(outputBrief({ tensor: { type: "Tensor", value: null } })).toBe("tensor：Tensor");
    expect(outputBrief({})).toBe("没有输出");
    // 多了只写前两段和共几项。
    expect(
        outputBrief({
            pose: { type: "Pose2D", value: POSE },
            measurements: {
                type: "std::vector<Measurement>",
                value: [measurement("宽", 1, "pass"), measurement("高", 2, "pass")],
            },
        }),
    ).toBe("1 个位姿；宽 1 mm 合格……共 3 项");
});

test("节点上的一行：状态、耗时、简要或原因", () => {
    const node = (fields: Partial<TryNodeResult>): TryNodeResult => ({
        id: "locate",
        op: "locate.shape_match",
        state: "ok",
        elapsed_ms: 12.34,
        error: null,
        outputs: {},
        ...fields,
    });
    expect(nodeResultText(node({ outputs: { pose: { type: "Pose2D", value: POSE } } }))).toBe(
        "12.3 ms · 1 个位姿",
    );
    expect(
        nodeResultText(node({ state: "error", error: { code: "NotFound", message: "no edge" } })),
    ).toBe("出错：no edge");
    expect(nodeResultText(node({ state: "not_run", elapsed_ms: null }))).toBe(
        "没跑到：前面的节点出错了",
    );
    expect(nodeResultText(node({ state: "skipped", elapsed_ms: null }))).toBe(
        "跳过：试跑不对外输出",
    );
});

test("试跑出错的说明：运行中、别人在跑、图不在了、加载出错带节点", () => {
    const error = (status: number, fields: Record<string, unknown>) =>
        toApiError(status, { error: { message: "detail", ...fields } }, null);
    for (const [status, reason, text] of [
        [409, "running", "正在运行，不能试跑"],
        [409, "busy", "别人正在试跑"],
        [404, "frame_gone", "这一帧已经不在了"],
        [404, "sample_not_found", "这张样图已经不在了"],
    ] as const) {
        const e = tryErrorOf(error(status, { code: "FailedPrecondition", reason }));
        expect(e.text).toContain(text);
        expect(e.detail).toBeNull();
    }
    const inputs = tryErrorOf(error(400, { code: "InvalidArgument", reason: "inputs_mismatch" }));
    expect(inputs.text).toContain("流程的输入和工位的相机对不上");
    expect(inputs.detail).toBe("detail");
    expect(tryErrorOf(error(400, { code: "InvalidArgument", node: "gauge" }))).toEqual({
        text: "节点 gauge 有问题，服务加载不了这个流程。",
        detail: "detail",
        node: "gauge",
    });
    expect(tryErrorOf(error(404, { code: "NotFound", node: "ghost" }))).toEqual({
        text: "节点 ghost 有问题，服务加载不了这个流程。",
        detail: "detail",
        node: "ghost",
    });
    expect(tryErrorOf(error(400, { code: "InvalidArgument" })).text).toBe("服务加载不了这个流程。");
    expect(tryErrorOf(error(500, { code: "Internal" })).text).toContain("试跑出错：");
    expect(tryErrorOf(new Error("boom")).text).toBe("试跑出错：Error: boom");
});

test("上传样图：先按大小挡，名字截到 255 字节，出错的说明", () => {
    expect(sampleFileProblem({ name: "a.png", size: 1 })).toBeNull();
    expect(sampleFileProblem({ name: "a.png", size: MAX_SAMPLE_BYTES })).toBeNull();
    expect(sampleFileProblem({ name: "a.png", size: 0 })).toBe("a.png 是空文件");
    expect(sampleFileProblem({ name: "big.png", size: MAX_SAMPLE_BYTES + 1 })).toBe(
        "big.png 有 64.0 MiB，超过 64 MiB，传不上去",
    );
    expect(sampleName("零件_0012.png")).toBe("零件_0012.png");
    // 中文三个字节一个字：85 个字 255 字节，第 86 个放不下。
    const long = "零".repeat(90);
    expect(sampleName(long)).toBe("零".repeat(85));
    expect(new TextEncoder().encode(sampleName(`${"a".repeat(254)}零`)).length).toBe(254);

    const error = (status: number, fields: Record<string, unknown>) =>
        toApiError(status, { error: { message: "detail", ...fields } }, null);
    expect(
        uploadErrorOf(error(400, { code: "InvalidArgument", reason: "bad_image" }), "x.tif"),
    ).toBe("认不出 x.tif：要是 PNG、JPEG、BMP、PGM 或 PPM 图片，也可能文件坏了。");
    expect(
        uploadErrorOf(error(400, { code: "InvalidArgument", reason: "image_too_large" }), "x.png"),
    ).toBe("x.png 太大：解出来的像素超过 256 MiB。");
    expect(uploadErrorOf(error(413, { code: "InvalidArgument" }), "x.png")).toBe(
        "x.png 超过 64 MiB，传不上去。",
    );
    expect(imageKey({ frame: 7 })).toBe("frame:7");
    expect(imageKey({ sample: 7 })).toBe("sample:7");
});

test("试跑发出去的流程去掉 ui，别的照原样", () => {
    const content = {
        format: "openinspect.flow",
        version: 1,
        inputs: [{ name: "image", type: "Image" }],
        nodes: [
            { id: "a", op: "locate", params: { x: 1 }, ui: { x: 10, y: 20 } },
            { id: "b", op: "caliper" },
            "bad",
        ],
        outputs: ["a.pose"],
        ui: { inputs: { image: { x: 0, y: 0 } } },
    };
    expect(tryContent(content)).toEqual({
        format: "openinspect.flow",
        version: 1,
        inputs: [{ name: "image", type: "Image" }],
        nodes: [{ id: "a", op: "locate", params: { x: 1 } }, { id: "b", op: "caliper" }, "bad"],
        outputs: ["a.pose"],
    });
    expect(content.ui).toBeDefined();
    expect(tryContent({ nodes: "x" })).toEqual({ nodes: "x" });
});

test("按节点身份键过滤试跑结果：改名、重建或换算子后清掉对不上的节点", () => {
    const node = (id: string, op: string): TryNodeResult => ({
        id,
        op,
        state: "ok",
        elapsed_ms: 1,
        error: null,
        outputs: {},
    });
    const results = [node("locate", "locate.shape_match"), node("caliper", "measure.caliper")];
    const resultKeys = new Map([
        ["locate", "1:locate.shape_match"],
        ["caliper", "2:measure.caliper"],
    ]);
    // 身份和算子都没变：保留。
    expect(filterTryNodes(results, resultKeys, new Map(resultKeys)).map((n) => n.id)).toEqual([
        "locate",
        "caliper",
    ]);
    // locate 改名后 ID 被别的算子复用、caliper 删除重建换了身份号：都清掉。
    const changed = new Map([
        ["old", "1:locate.shape_match"],
        ["locate", "3:judge.constant"],
        ["caliper", "4:measure.caliper"],
    ]);
    expect(filterTryNodes(results, resultKeys, changed)).toEqual([]);

    // 节点身份键没变时沿用原 Map，变了返回新 Map。
    const same = new Map([
        ["locate", "1:locate.shape_match"],
        ["caliper", "2:measure.caliper"],
    ]);
    expect(reuseNodeKeys(resultKeys, same)).toBe(resultKeys);
    expect(reuseNodeKeys(resultKeys, changed)).toBe(changed);
    expect(reuseNodeKeys(resultKeys, new Map([["locate", "1:locate.shape_match"]]))).not.toBe(
        resultKeys,
    );
});
