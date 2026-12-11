// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 出错的返回（接口文档第 1 节）。

import { expect, test } from "@playwright/test";
import { ApiError, describeError, isTokenRejected, toApiError } from "../../src/api/errors";

function body(code: string, reason: string | undefined, message: string): unknown {
    return { error: reason === undefined ? { code, message } : { code, reason, message } };
}

test("按接口文档的格式取 code、reason、message", () => {
    const e = toApiError(409, body("FailedPrecondition", "running", "stop first"), null);
    expect(e).toBeInstanceOf(ApiError);
    expect([e.status, e.code, e.reason, e.message]).toEqual([
        409,
        "FailedPrecondition",
        "running",
        "stop first",
    ]);
    expect(describeError(e)).toBe("正在运行，请先停止");

    const noReason = toApiError(403, body("PermissionDenied", undefined, "engineer only"), null);
    expect(noReason.reason).toBe("");
    expect(describeError(noReason)).toBe("没有权限");
});

test("正文不是接口文档的格式时按 HTTP 状态码给 code", () => {
    expect(toApiError(503, null, null).code).toBe("Unavailable");
    expect(toApiError(404, { message: "x" }, null).code).toBe("NotFound");
    expect(toApiError(502, "Bad Gateway", null).code).toBe("Internal");
    expect(describeError(toApiError(418, null, null))).toBe("服务内部出错，请看服务的日志");
});

test("登录相关的说明", () => {
    const bad = toApiError(401, body("Unauthenticated", "bad_credentials", "wrong"), null);
    expect(describeError(bad)).toBe("用户名或密码不对");
    expect(isTokenRejected(bad)).toBe(false);

    for (const reason of ["token_expired", "token_invalid"]) {
        const e = toApiError(401, body("Unauthenticated", reason, "x"), null);
        expect(isTokenRejected(e)).toBe(true);
        expect(describeError(e)).toContain("重新登录");
    }
    expect(
        isTokenRejected(toApiError(401, body("Unauthenticated", "login_required", "x"), null)),
    ).toBe(false);
});

test("429 显示 Retry-After 的秒数，Retry-After 不是整数时不显示", () => {
    const e = toApiError(429, body("TooManyRequests", undefined, "wait"), "287");
    expect(e.retryAfterSec).toBe(287);
    expect(describeError(e)).toBe("登录失败次数太多，请 287 秒后再试");
    const odd = toApiError(
        429,
        body("TooManyRequests", undefined, "wait"),
        "Wed, 21 Oct 2026 07:28:00 GMT",
    );
    expect(odd.retryAfterSec).toBeNull();
    expect(describeError(odd)).toBe("登录失败次数太多，请稍后再试");
});

test("没连上服务", () => {
    expect(describeError(new ApiError(0, "Unavailable", "", "network"))).toBe("连不上检测服务");
});
