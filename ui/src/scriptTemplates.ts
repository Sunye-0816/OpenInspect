// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 新建 Python 算子用的模板，在 templates/ 里，python/tests/test_script_templates.py 真的跑它们。

import findSpots from "./templates/find_spots.py?raw";
import measureSize from "./templates/measure_size.py?raw";
import processImage from "./templates/process_image.py?raw";

export interface ScriptTemplate {
    id: string;
    text: string;
    source: string;
}

// 开头两行是我们自己的版权声明，用户写的脚本里不要。
const body = (file: string) => file.split("\n").slice(2).join("\n");

export const SCRIPT_TEMPLATES: readonly [ScriptTemplate, ...ScriptTemplate[]] = [
    { id: "find_spots", text: "找缺陷：找黑点，数一数，太多不合格", source: body(findSpots) },
    { id: "measure_size", text: "量尺寸：量零件的长和宽", source: body(measureSize) },
    { id: "process_image", text: "处理图像：弄平光照，交给后面的算子", source: body(processImage) },
];
