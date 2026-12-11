// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 保存流程出错时的说明（接口文档 3.5）。

import { expect, test } from "@playwright/test";
import { ApiError, toApiError } from "../../src/api/errors";
import { nodeOfError, saveErrorOf } from "../../src/flow/saveErrors";

function error(status: number, fields: Record<string, unknown>): ApiError {
    return toApiError(status, { error: { message: "detail", ...fields } }, null);
}

test("运行中、锁、版本、文件已经在了：只给说明，不带服务的原文", () => {
    for (const [status, reason, text] of [
        [409, "running", "正在运行，不能保存"],
        [409, "lock_required", "这个流程已经不在你手里"],
        [409, "locked", "别人锁上了这个流程"],
        [412, "revision_mismatch", "别人改过这个流程"],
        [412, "file_exists", "别人刚建好了这个流程文件"],
    ] as const) {
        const e = saveErrorOf(error(status, { code: "FailedPrecondition", reason }));
        expect(e.text).toContain(text);
        expect(e.detail).toBeNull();
        expect(e.node).toBeNull();
    }
});

test("相机对不上、节点加载出错：带服务的原文，节点的给出节点", () => {
    const inputs = saveErrorOf(error(400, { code: "InvalidArgument", reason: "inputs_mismatch" }));
    expect(inputs.text).toContain("流程的输入和工位的相机对不上");
    expect(inputs.detail).toBe("detail");

    const failed = error(400, { code: "InvalidArgument", node: "gauge" });
    expect(nodeOfError(failed)).toBe("gauge");
    expect(saveErrorOf(failed)).toEqual({
        text: "节点 gauge 有问题，服务加载不了这个流程，没有保存。",
        detail: "detail",
        node: "gauge",
    });
    // 算子不存在是 404，也带节点。
    expect(saveErrorOf(error(404, { code: "NotFound", node: "ghost" })).node).toBe("ghost");

    const noNode = saveErrorOf(error(400, { code: "InvalidArgument" }));
    expect(noNode).toEqual({
        text: "服务加载不了这个流程，没有保存。",
        detail: "detail",
        node: null,
    });
    expect(nodeOfError(error(400, { code: "InvalidArgument", node: "" }))).toBeNull();
});

test("别的错误：按错误码说明，改动还留着", () => {
    const offline = saveErrorOf(new ApiError(0, "Unavailable", "", "cannot reach the service"));
    expect(offline.text).toBe("保存出错：连不上检测服务。改动还留着。");
    expect(saveErrorOf(error(403, { code: "PermissionDenied" })).text).toBe(
        "保存出错：没有权限。改动还留着。",
    );
    expect(saveErrorOf(new Error("boom")).text).toBe("保存出错：Error: boom");
});
