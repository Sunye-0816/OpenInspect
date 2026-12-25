// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行中调参数的纯函数与错误说明测试（liveParams.ts、liveParamErrors.ts、runState.ts）。

import { expect, test } from "@playwright/test";
import { ApiError } from "../../src/api/errors";
import type { OperatorInfo, ParamInfo, RunState } from "../../src/api/types";
import {
    applyChangesToFlowContent,
    collectPendingChanges,
    diskRevision,
    effectiveParamState,
    paramKey,
    pruneMatchingEdits,
    scanLiveParams,
    toApiChanges,
    toRevertChanges,
    withParamEdit,
} from "../../src/flow/liveParams";
import { liveParamErrorOf, LOCK_LOST_TEXT } from "../../src/flow/liveParamErrors";
import { applyMessage } from "../../src/live/runState";

function param(p: Partial<ParamInfo> & Pick<ParamInfo, "name" | "label" | "type">): ParamInfo {
    return {
        description: "",
        default: "",
        unit: "",
        choices: [],
        advanced: false,
        ...p,
    };
}

const OPS = new Map<string, OperatorInfo>([
    [
        "detect.rf_detr",
        {
            name: "detect.rf_detr",
            label: "目标检测",
            version: "1.0.0",
            license: "Apache-2.0",
            summary: "",
            side_effects: false,
            inputs: [],
            outputs: [],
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
                    min: 0,
                    max: 1000,
                    advanced: true,
                }),
            ],
        },
    ],
    [
        "io.modbus_tcp",
        {
            name: "io.modbus_tcp",
            label: "写 PLC",
            version: "1.0.0",
            license: "Apache-2.0",
            summary: "",
            side_effects: true,
            inputs: [],
            outputs: [],
            params: [param({ name: "host", label: "地址", type: "std::string", default: "" })],
        },
    ],
    [
        "judge.none",
        {
            name: "judge.none",
            label: "空算子",
            version: "1.0.0",
            license: "Apache-2.0",
            summary: "",
            side_effects: false,
            inputs: [],
            outputs: [],
            params: [],
        },
    ],
]);

test("scanLiveParams 按流程顺序挑出可改参数，跳过无参数、全 needs_stop 和副作用节点", () => {
    const content = {
        nodes: [
            { id: "n0", op: "judge.none" },
            { id: "plc", op: "io.modbus_tcp", params: { host: "127.0.0.1" } },
            { id: "detect", op: "detect.rf_detr", params: { score_threshold: 0.4 } },
        ],
    };
    const scan = scanLiveParams(content, OPS);
    expect(scan.hasUnknownOperators).toBe(false);
    expect(scan.groups.map((g) => g.nodeId)).toEqual(["detect"]);
    expect(scan.groups[0]?.common.map((p) => p.name)).toEqual(["score_threshold"]);
    expect(scan.groups[0]?.advanced.map((p) => p.name)).toEqual(["max_detections"]);
});

test("改动记录、摘要、恢复默认和改回去载荷（未写过的旧值发 null）", () => {
    const content = {
        nodes: [{ id: "detect", op: "detect.rf_detr", params: { score_threshold: 0.4 } }],
    };
    const { groups } = scanLiveParams(content, OPS);
    const thr = groups[0]!.common[0]!;
    const maxDet = groups[0]!.advanced[0]!;

    let edits = new Map<string, unknown>();
    // 改已写过的参数
    edits = withParamEdit(edits, content, "detect", thr, 0.65);
    // 改文件里没写过的参数（用默认值 100）
    edits = withParamEdit(edits, content, "detect", maxDet, 50);

    const pending = collectPendingChanges(content, groups, edits);
    expect(pending.map((p) => `${p.label} ${p.oldText} → ${p.newText}`)).toEqual([
        "置信度阈值 0.4 → 0.65",
        "最多检出 100 → 50",
    ]);
    expect(toApiChanges(pending)).toEqual([
        { node: "detect", param: "score_threshold", value: 0.65 },
        { node: "detect", param: "max_detections", value: 50 },
    ]);
    // score_threshold 原来写过 0.4，改回去发 0.4；max_detections 原来没写，改回去发 null。
    expect(toRevertChanges(pending)).toEqual([
        { node: "detect", param: "score_threshold", value: 0.4 },
        { node: "detect", param: "max_detections", value: null },
    ]);

    // 改回和文件一样时自动清掉
    edits = withParamEdit(edits, content, "detect", thr, 0.4);
    edits = withParamEdit(edits, content, "detect", maxDet, 100);
    expect(edits.size).toBe(0);

    // 恢复默认值（写过的发 null，没写过的不算改动）
    edits = withParamEdit(edits, content, "detect", thr, null);
    edits = withParamEdit(edits, content, "detect", maxDet, null);
    expect(edits.has(paramKey("detect", "score_threshold"))).toBe(true);
    expect(edits.has(paramKey("detect", "max_detections"))).toBe(false);
    expect(effectiveParamState(content, "detect", thr, edits)).toEqual({
        value: 0.5,
        written: false,
        problem: null,
    });

    // applyChangesToFlowContent 与 pruneMatchingEdits
    const applied = applyChangesToFlowContent(content, [
        { node: "detect", param: "score_threshold", value: null },
        { node: "detect", param: "max_detections", value: 50 },
    ]) as Record<string, unknown>;
    const pruned = pruneMatchingEdits(
        new Map([
            [paramKey("detect", "score_threshold"), null],
            [paramKey("detect", "max_detections"), 25],
        ]),
        applied,
        groups,
    );
    expect([...pruned.entries()]).toEqual([[paramKey("detect", "max_detections"), 25]]);
});

test("liveParamErrorOf 覆盖全部错误码、节点/参数高亮和网络不确定状态", () => {
    expect(
        liveParamErrorOf(new ApiError(409, "FailedPrecondition", "stopping", "stopping")).text,
    ).toBe("正在停止运行，停完再应用。");

    const locked = liveParamErrorOf(
        new ApiError(409, "FailedPrecondition", "locked", "locked", null, {
            error: { code: "FailedPrecondition", reason: "locked", message: "locked" },
            lock: { user: "zhang" },
        }),
    );
    expect(locked.text).toBe("zhang 正在改这个流程，等改完再来。");
    expect(locked.needsRelock).toBe(true);

    const lockReq = liveParamErrorOf(
        new ApiError(409, "FailedPrecondition", "lock_required", "lock first"),
    );
    expect(lockReq.text).toBe(LOCK_LOST_TEXT);
    expect(lockReq.needsRelock).toBe(true);

    const rev = liveParamErrorOf(
        new ApiError(412, "FailedPrecondition", "revision_mismatch", "changed"),
    );
    expect(rev.text).toBe("别人改过这个流程，重新读一遍再改。");
    expect(rev.needsReload).toBe(true);

    const needsStop = liveParamErrorOf(
        new ApiError(409, "FailedPrecondition", "needs_stop", "stop first", null, {
            error: {
                code: "FailedPrecondition",
                reason: "needs_stop",
                message: "stop first",
                node: "detect",
                param: "model_path",
            },
        }),
    );
    expect(needsStop.text).toBe("这个参数要先停止运行才能改。");
    expect([needsStop.node, needsStop.param]).toEqual(["detect", "model_path"]);

    expect(
        liveParamErrorOf(new ApiError(409, "FailedPrecondition", "flow_file_changed", "changed"))
            .text,
    ).toBe("流程文件在开始运行以后改过，停止再开始运行才能在这里改。");

    const loadErr = liveParamErrorOf(
        new ApiError(400, "InvalidArgument", "", "upper must be >= lower", null, {
            error: {
                code: "InvalidArgument",
                reason: "",
                message: "upper must be >= lower",
                node: "gauge",
                param: "upper",
            },
        }),
    );
    expect([loadErr.node, loadErr.param, loadErr.detail]).toEqual([
        "gauge",
        "upper",
        "upper must be >= lower",
    ]);

    const net = liveParamErrorOf(new ApiError(0, "Unavailable", "", "cannot reach the service"));
    expect(net.uncertain).toBe(true);
    expect(net.text).toContain("不知道有没有改成");

    const timeout = liveParamErrorOf(new ApiError(504, "DeadlineExceeded", "", "timeout"));
    expect(timeout.uncertain).toBe(true);
    expect(timeout.text).toContain("不知道有没有改成");
});

test("applyMessage 收到带 applied 的 config_changed 时更新工位 flow_revision", () => {
    const initial: RunState = {
        state: "running",
        started_at: "2026-12-25T10:00:00.000+08:00",
        started_by: "eng",
        last_error: null,
        stations: [
            {
                id: "top",
                state: "running",
                camera_message: "",
                trigger: "camera",
                trigger_ready: null,
                backends: [],
                flow_revision: "rev-1",
                total: {} as RunState["stations"][0]["total"],
            },
            {
                id: "other",
                state: "running",
                camera_message: "",
                trigger: "camera",
                trigger_ready: null,
                backends: [],
                flow_revision: "rev-other",
                total: {} as RunState["stations"][0]["total"],
            },
        ],
    };
    const next = applyMessage(initial, {
        type: "config_changed",
        time: "2026-12-25T10:01:00.000+08:00",
        what: "flow",
        stations: ["top"],
        revision: "rev-2",
        applied: [{ station: "top", from_seq: 12 }],
        by: "eng",
    });
    expect(next?.stations.map((s) => s.flow_revision)).toEqual(["rev-2", "rev-other"]);
});

test("diskRevision：读完以后又收到这个工位的推送才以推送为准", () => {
    const read = { revision: "aaaa", seq: 3 };
    const event = { seq: 4, stations: ["top"], revision: "bbbb", by: "zhang" };
    expect(diskRevision("top", read, null)).toBe("aaaa");
    expect(diskRevision("top", read, event)).toBe("bbbb");
    expect(diskRevision("top", { ...read, seq: 4 }, event)).toBe("aaaa");
    expect(diskRevision("side", read, event)).toBe("aaaa");
    expect(diskRevision("top", read, { ...event, revision: null })).toBe("aaaa");
});
