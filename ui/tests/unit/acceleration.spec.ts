// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { expect, test } from "@playwright/test";
import {
    checkableModels,
    checkFailure,
    compareText,
    deviceLabel,
    runtimeFileProblem,
    stateNote,
} from "../../src/acceleration";
import type { Acceleration, GpuCheck, ModelInfo, StationRun } from "../../src/api/types";
import { ACCELERATION, gpuCheck } from "../e2e/accelerationSamples";

function station(...backends: string[]): StationRun {
    return {
        id: "top",
        state: "running",
        camera_message: "",
        trigger: "camera",
        trigger_ready: null,
        total: {} as StationRun["total"],
        backends: backends.map((backend, i) => ({ node: `n${i + 1}`, backend })),
    };
}

test("状态怎么说", () => {
    const gpu = { name: "GTX 1080", driver: "591.44", problem: "not_supported" } as const;
    const cases: [Partial<Acceleration>, string, string][] = [
        [{ state: "on" }, "ok", "在显卡上跑"],
        [{ state: "off", check_needed: true }, "off", "先在下面选一个模型做显卡检查"],
        [{ state: "off", check_needed: false }, "off", "可以打开"],
        [{ state: "not_installed" }, "off", "还没装 NVIDIA 的运行库"],
        [{ state: "outdated" }, "warn", "要装新版本的运行库"],
        [{ state: "broken" }, "warn", "要重新装"],
        [{ state: "no_gpu", gpu: null }, "warn", "没有找到 NVIDIA 显卡"],
        [{ state: "no_gpu", gpu }, "warn", "GTX 1080 太旧，要 GTX 16、RTX 20 系列"],
        [
            { state: "no_gpu", gpu: { ...gpu, problem: "driver_too_old" } },
            "warn",
            "驱动 591.44 太旧",
        ],
    ];
    for (const [change, level, text] of cases) {
        const note = stateNote({ ...ACCELERATION, ...change });
        expect(note.level).toBe(level);
        expect(note.text).toContain(text);
    }
});

test("选错的运行库文件在上传以前就看得出来", () => {
    const size = ACCELERATION.package?.size_bytes ?? 0;
    expect(runtimeFileProblem(ACCELERATION, { name: "a.whl", size })).toBeNull();
    const problem = runtimeFileProblem(ACCELERATION, { name: "b.whl", size: 1024 * 1024 });
    expect(problem).toContain("win_amd64.whl，72.9 MB，选的 b.whl 是 1.0 MB");
});

test("只有能用的检测、分割、缺陷检测模型能检查", () => {
    const model = (name: string, task: string, problem: ModelInfo["problem"] = null) =>
        ({ name, meta: { task }, problem }) as ModelInfo;
    const broken = model("坏的", "detect", { code: "missing_file", message: "model.onnx" });
    const list = [model("a", "detect"), model("b", "classify"), broken, model("c", "anomaly")];
    expect(checkableModels(list).map((m) => m.name)).toEqual(["a", "c"]);
});

test("没通过的原因", () => {
    expect(checkFailure(gpuCheck())).toBeNull();
    const failed = (reason: string | undefined): GpuCheck =>
        gpuCheck({
            state: "failed",
            steps: [
                { id: "gpu", state: "ok", error: null },
                {
                    id: "runtime",
                    state: "failed",
                    error: { code: "Internal", reason, message: "why" },
                },
            ],
        });
    expect(checkFailure(failed("gpu_not_accessible"))).toContain("检测服务用不了它");
    expect(checkFailure(failed(undefined))).toBe("没通过：why");
});

test("比出来差多少", () => {
    expect(compareText(gpuCheck({ compare: null }))).toBeNull();
    const compare = gpuCheck().compare as NonNullable<GpuCheck["compare"]>;
    const text = (change: Partial<typeof compare>) =>
        compareText(gpuCheck({ compare: { ...compare, ...change } }));
    expect(text({})).toBe("20 张图，14 个目标都对得上：框最多差 0.03 像素，分数最多差 0.0004");
    expect(text({ unmatched: 2, max_box_diff_px: null })).toContain("2 个对不上：框最多差 —");
    expect(text({ targets: 0, generated: true, images: 3 })).toBe(
        "软件自己生成的 3 张图：两边都没有找到目标",
    );
    expect(text({ targets: null, unmatched: null, max_map_diff: 0.0021 })).toBe(
        "20 张图：分数最多差 0.0004，热力图最多差 0.0021",
    );
});

test("运行画面上的显卡、CPU 标签", () => {
    const on: Acceleration = { ...ACCELERATION, state: "on" };
    const label = (s: StationRun, a: Acceleration | null) => deviceLabel(s, a)?.text ?? null;
    expect(label(station(), on)).toBeNull();
    expect(label(station("infer.tensorrt"), on)).toBe("显卡");
    expect(label(station("infer.tensorrt"), null)).toBe("显卡");
    expect(label(station("infer.tensorrt", "infer.openvino"), on)).toBe("显卡 + CPU");
    expect(deviceLabel(station("infer.openvino"), on)).toEqual({
        text: "CPU",
        detail: "n1：infer.openvino",
        warn: true,
    });
    // 本来就没打算用显卡的不提醒；装好以后显卡不见了的要提醒。
    const cpu = station("infer.openvino");
    expect(label(cpu, null)).toBeNull();
    expect(label(cpu, { ...ACCELERATION, state: "off" })).toBeNull();
    expect(label(cpu, { ...ACCELERATION, state: "no_gpu", runtime: null })).toBeNull();
    expect(label(cpu, { ...ACCELERATION, state: "no_gpu" })).toBe("CPU");
});
