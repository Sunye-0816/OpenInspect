// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 显卡加速的测试用的状态和检查结果，格式同接口文档 3.25。用时是编的，不是测出来的。

import type { Acceleration, GpuCheck } from "../../src/api/types";

export const ACCELERATION: Acceleration = {
    state: "off",
    error: null,
    gpu: { name: "NVIDIA GeForce RTX 4060", driver: "591.44", problem: null },
    runtime: {
        version: "1.8.2.18",
        installed_by: "boss",
        installed_at: "2026-12-24T10:00:00.000+08:00",
    },
    package: {
        version: "1.8.2.18",
        file: "tensorrt_rtx_cu12_libs-1.8.2.18-py3-none-win_amd64.whl",
        size_bytes: 76448160,
        sha256: "c067bbc1b64a94e67e28d249e6c37055cf7e98a4868cbd87005ff54a9d75022a",
        urls: [
            { source: "official", url: "https://files.pythonhosted.org/packages/x.whl" },
            { source: "china", url: "https://mirrors.aliyun.com/pypi/packages/x.whl" },
        ],
        license: {
            name: "NVIDIA TensorRT for RTX License Agreement (2025-04-21)",
            url: "https://developer.download.nvidia.com/licenses/x.pdf",
        },
    },
    check_needed: true,
    cache_bytes: 0,
};

const TIMING = { mean: 1, p50: 1, p95: 2, max: 3 };

export function gpuCheck(change: Partial<GpuCheck> = {}): GpuCheck {
    return {
        id: 3,
        state: "passed",
        request: { model: "零件A-第3版", images: { records: [42] }, runs: 100 },
        started_by: "eng",
        started_at: "2026-12-24T10:05:00.000+08:00",
        finished_at: "2026-12-24T10:06:10.000+08:00",
        progress: { fraction: 1, remaining_sec: 0 },
        steps: (["gpu", "runtime", "compute", "load", "compare", "speed"] as const).map((id) => ({
            id,
            state: "ok",
            error: null,
        })),
        environment: {
            service_version: "0.1.0",
            os: "Windows 11 (26100)",
            gpu: "NVIDIA GeForce RTX 4060",
            driver: "591.44",
            runtime: "1.8.2.18",
        },
        load: { compile_ms: 5200, cached_ms: 640 },
        compare: {
            reference: "infer.openvino",
            images: 20,
            generated: false,
            targets: 14,
            unmatched: 0,
            max_box_diff_px: 0.03,
            max_score_diff: 0.0004,
            max_map_diff: null,
        },
        speed: { runs: 100, gpu_ms: TIMING, cpu_ms: { mean: 4, p50: 4, p95: 5, max: 6 } },
        ...change,
    };
}
