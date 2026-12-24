// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 账号的名字和密码存之前的检查，和服务的规定一样（接口文档第 2 节“账号文件”）。

import { expect, test } from "@playwright/test";
import { newPasswordProblem, userNameProblem } from "../../src/accounts";

test("名字", () => {
    for (const name of ["zhang", "李四", "a/b", "..", "字".repeat(32), "😀".repeat(32)])
        expect(userNameProblem(name, ["li"])).toBeNull();
    expect(userNameProblem("", [])).toBe("还没填名字");
    for (const name of ["li si", "li\tsi", "li\u3000si", "li\u0007"])
        expect(userNameProblem(name, [])).toBe("名字里不能有空格");
    expect(userNameProblem("字".repeat(33), [])).toBe("名字最多 32 个字");
    expect(userNameProblem("li", ["zhang", "li"])).toBe("已经有这个名字");
    expect(userNameProblem("Li", ["li"])).toBeNull();
});

test("密码", () => {
    for (const p of ["12345678", "密码密码密码密码", " 8 chars", "x".repeat(128)])
        expect(newPasswordProblem(p, p)).toBeNull();
    expect(newPasswordProblem("1234567", "1234567")).toBe("密码至少 8 个字符");
    expect(newPasswordProblem("😀".repeat(7), "😀".repeat(7))).toBe("密码至少 8 个字符");
    expect(newPasswordProblem("x".repeat(129), "x".repeat(129))).toContain("密码太长");
    expect(newPasswordProblem("字".repeat(43), "字".repeat(43))).toContain("密码太长");
    expect(newPasswordProblem("12345678", "12345679")).toBe("两遍输的密码不一样");
});
