// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 试跑（接口文档 3.11）和样图（3.12）给人看的部分：节点上写的状态和输出简要、出错的说明、上传样图前按大小挡。
// 输出是服务发来的 JSON，形状不对的跳过，不报错。

import { ApiError, describeError } from "../api/errors";
import type { TryImageRef, TryNodeResult, TryNodeState } from "../api/types";
import type { OutputValue } from "../live/messages";
import { oneLineText, outputItems } from "../outputs";
import { formatFixed, formatNumber } from "../text";
import { nodeOfError } from "./saveErrors";

export const TRY_STATE_TEXT: Record<TryNodeState, string> = {
    ok: "跑完",
    error: "出错",
    not_run: "没跑到",
    skipped: "跳过",
};

export const SKIPPED_TITLE =
    "试跑时不运行对外输出的节点（比如发给 PLC 的），也不运行要用到它们输出的节点。";

// 几何类型写个数：[量词, 名称]。
const COUNTED: Record<string, [string, string]> = {
    Pose2D: ["个", "位姿"],
    Detection: ["个", "检测结果"],
    Region: ["个", "区域"],
    Line2D: ["条", "直线"],
    Circle2D: ["个", "圆"],
};

function isRecord(v: unknown): v is Record<string, unknown> {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

function finite(v: unknown): number | null {
    return typeof v === "number" && Number.isFinite(v) ? v : null;
}

// 一个输出端口写成几段简要（测量一个一段）。认不出的类型写类型名。
function briefParts(port: string, out: OutputValue): string[] {
    const list = /^std::vector<(.+)>$/.exec(out.type);
    const element = list === null ? out.type : (list[1] ?? "");
    const counted = COUNTED[element];
    if (counted !== undefined) {
        const n = list === null ? 1 : Array.isArray(out.value) ? out.value.length : 0;
        return [`${n} ${counted[0]}${counted[1]}`];
    }
    if (element === "Measurement") {
        return outputItems({ [port]: out }).flatMap((item) => {
            if (item.kind !== "measurement") return [];
            const unit = item.unit === "" ? "" : ` ${item.unit}`;
            const verdict =
                item.verdict === "pass"
                    ? " 合格"
                    : item.verdict === "fail"
                      ? item.value === null
                          ? " 没测到"
                          : " 超限"
                      : "";
            return [`${item.name} ${formatNumber(item.value)}${unit}${verdict}`];
        });
    }
    if (out.type === "AnomalyResult") {
        const score = isRecord(out.value) ? finite(out.value.score) : null;
        return [`异常分数 ${formatFixed(score, 3)}`];
    }
    if (out.type === "Image") {
        const v = out.value;
        return isRecord(v) && finite(v.width) !== null && finite(v.height) !== null
            ? [`图像 ${String(v.width)}×${String(v.height)}`]
            : ["图像"];
    }
    if (list !== null) return [`${port} ${Array.isArray(out.value) ? out.value.length : 0} 项`];
    const item = outputItems({ [port]: out })[0];
    if (item?.kind === "value") return [`${port}：${item.text}`];
    if (item?.kind === "text") return [`${port}：${oneLineText(item.text)}`];
    return [`${port}：${out.type}`];
}

// 节点上写的输出简要，例如“1 个位姿”“宽 12.034 mm 合格”。最多 maxParts 段，多的写共几项。
export function outputBrief(outputs: Readonly<Record<string, OutputValue>>, maxParts = 2): string {
    const parts: string[] = [];
    for (const [port, out] of Object.entries(outputs)) {
        if (isRecord(out) && typeof out.type === "string") parts.push(...briefParts(port, out));
    }
    if (parts.length === 0) return "没有输出";
    if (parts.length <= maxParts) return parts.join("；");
    return `${parts.slice(0, maxParts).join("；")}……共 ${parts.length} 项`;
}

// 节点上的一行：状态、耗时、输出简要或者出错的原因。
export function nodeResultText(node: TryNodeResult): string {
    switch (node.state) {
        case "ok":
            return `${formatFixed(node.elapsed_ms, 1)} ms · ${outputBrief(node.outputs)}`;
        case "error":
            return node.error === null ? "出错" : `出错：${node.error.message}`;
        case "not_run":
            return "没跑到：前面的节点出错了";
        case "skipped":
            return "跳过：试跑不对外输出";
    }
}

// 试跑请求出错时（没跑起来）给人看的说明；能对应到节点的给出节点，界面把它标红、选中。
export interface TryError {
    text: string;
    // 服务给的原文（英文），没有时为 null。
    detail: string | null;
    node: string | null;
}

export function tryErrorOf(e: unknown): TryError {
    if (!(e instanceof ApiError))
        return { text: `试跑出错：${String(e)}`, detail: null, node: null };
    const detail = e.message === "" ? null : e.message;
    const plain = (text: string): TryError => ({ text, detail: null, node: null });
    switch (e.reason) {
        case "running":
            return plain("正在运行，不能试跑（会和产线抢 CPU、显卡）。先停止运行再试。");
        case "busy":
            return plain("别人正在试跑、重跑或者做显卡检查，同一时间只能跑一个。等一下再试。");
        case "images_mismatch":
        case "input_not_found":
            return plain("这一件和现在的相机对不上，请重新选一件或为每台相机重选样图。");
        case "frame_gone":
            return plain("这一帧已经不在了（开始运行以后留着的帧会换掉），换一帧或者一张样图。");
        case "sample_not_found":
            return plain("这张样图已经不在了（服务重启过，或者样图多了被挤掉），换一张。");
        case "inputs_mismatch":
            return {
                text: "流程的输入和工位的相机对不上，跑不了：每台相机对应流程的一个输入，类型要是 Image。",
                detail,
                node: null,
            };
    }
    const node = nodeOfError(e);
    if (node !== null) {
        return { text: `节点 ${node} 有问题，服务加载不了这个流程。`, detail, node };
    }
    if (e.status === 400) return { text: "服务加载不了这个流程。", detail, node: null };
    return plain(`试跑出错：${describeError(e)}`);
}

// 样图最大 64 MiB（3.12）。浏览器上传时不等服务先回话，超了要传完才知道，所以先按大小挡。
export const MAX_SAMPLE_BYTES = 64 * 1024 * 1024;

function mib(bytes: number): string {
    return (bytes / 1024 / 1024).toFixed(1);
}

// 选的文件能不能传：不能时返回原因。
export function sampleFileProblem(file: { name: string; size: number }): string | null {
    if (file.size === 0) return `${file.name} 是空文件`;
    if (file.size > MAX_SAMPLE_BYTES) {
        return `${file.name} 有 ${mib(file.size)} MiB，超过 64 MiB，传不上去`;
    }
    return null;
}

// 样图的名字最长 255 字节（UTF-8），长了按字截掉。
export function sampleName(fileName: string): string {
    const encoder = new TextEncoder();
    let name = "";
    let bytes = 0;
    for (const ch of fileName) {
        const n = encoder.encode(ch).length;
        if (bytes + n > 255) break;
        name += ch;
        bytes += n;
    }
    return name;
}

export function uploadErrorOf(e: unknown, fileName: string): string {
    if (!(e instanceof ApiError)) return `上传 ${fileName} 出错：${String(e)}`;
    if (e.reason === "bad_image") {
        return `认不出 ${fileName}：要是 PNG、JPEG、BMP、PGM 或 PPM 图片，也可能文件坏了。`;
    }
    if (e.reason === "image_too_large") return `${fileName} 太大：解出来的像素超过 256 MiB。`;
    if (e.status === 413) return `${fileName} 超过 64 MiB，传不上去。`;
    return `上传 ${fileName} 出错：${describeError(e)}`;
}

// 试跑发出去的流程：去掉顶层和节点的 ui（只是画图的位置）。服务按内容决定用不用留着的、加载好的流程，
// 挪一下节点不用重新加载；“改了就试跑”也只看去掉 ui 以后变没变。
export function tryContent(content: Readonly<Record<string, unknown>>): Record<string, unknown> {
    const { ui: _ui, ...rest } = content;
    if (!Array.isArray(rest.nodes)) return rest;
    return {
        ...rest,
        nodes: rest.nodes.map((n: unknown) => {
            if (!isRecord(n)) return n;
            const { ui: _nodeUi, ...node } = n;
            return node;
        }),
    };
}

// 试跑用的图在列表里的键，比较两次选的是不是同一张。
export function imageKey(ref: TryImageRef): string {
    if ("samples" in ref) return "samples:" + JSON.stringify(ref.samples);
    if ("record" in ref) return `record:${ref.record}`;
    return "frame" in ref ? `frame:${ref.frame}` : `sample:${ref.sample}`;
}

// 过滤出仍然对应当前流程节点的试跑结果：节点 ID、身份号与算子名都要和试跑那一版一致，
// 改名、删掉重建、换算子或撤销回不同节点后自动清掉对不上的旧结果。
export function filterTryNodes(
    nodes: readonly TryNodeResult[],
    resultKeys: ReadonlyMap<string, string>,
    currentKeys: ReadonlyMap<string, string>,
): TryNodeResult[] {
    return nodes.filter((n) => {
        const cur = currentKeys.get(n.id);
        return cur !== undefined && cur === resultKeys.get(n.id);
    });
}

// 节点身份键没变时沿用上一次的 Map，避免挪节点、改参数时触发结果过滤和试跑图层无谓重算。
export function reuseNodeKeys(
    prev: ReadonlyMap<string, string>,
    next: ReadonlyMap<string, string>,
): ReadonlyMap<string, string> {
    if (prev.size !== next.size) return next;
    for (const [id, key] of next) {
        if (prev.get(id) !== key) return next;
    }
    return prev;
}
