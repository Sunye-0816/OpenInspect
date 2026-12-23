// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 数据集用的纯函数：选的文件夹里哪些文件要传、少了什么，检查出的问题怎么说（docs/api/service-api.md 3.20）。

import type { DatasetInfo, DatasetKind, DatasetProblem } from "./api/types";
import { modelNameError } from "./models";

export const DATASET_KIND_TEXT: Record<DatasetKind, string> = {
    labeled: "标好的图（检测、分割）",
    good_defect: "良品图（缺陷检测）",
};

export const DATASET_STATE_TEXT: Record<DatasetInfo["state"], string> = {
    unchecked: "还没检查",
    checking: "正在检查",
    ready: "能用",
    invalid: "有问题",
};

// 服务的上限。
const MAX_FILES = 20000;
const MAX_FILE_BYTES = 64 * 1024 * 1024;
const MAX_PATH_PARTS = 4;

const IMAGE = /\.(png|jpe?g|bmp|pgm|ppm)$/i;
const LABEL = /\.(txt|json)$/i;

export interface FolderFile {
    // 从选的文件夹开始的路径（浏览器给的 webkitRelativePath），例如“零件A/images/0001.jpg”。
    path: string;
    size: number;
}

export interface PickedFolder<F extends FolderFile> {
    // 文件夹的名字，当数据集默认的名字。
    name: string;
    // 要传的文件和在数据集里的路径（去掉了文件夹的名字）。
    files: { path: string; file: F }[];
    images: number;
    labels: number;
    bytes: number;
    // 用不着、不传的有几个，例如说明文件。
    skipped: number;
    // 不能传的原因，能传时为 null。
    problem: string | null;
}

export function pickFolder<F extends FolderFile>(
    all: readonly F[],
    kind: DatasetKind,
): PickedFolder<F> {
    const name = all[0]?.path.split("/")[0] ?? "";
    const files: { path: string; file: F }[] = [];
    let images = 0;
    let labels = 0;
    let bytes = 0;
    let bad: string | null = null;
    for (const file of all) {
        const parts = file.path.split("/").slice(1);
        const path = parts.join("/");
        const image = IMAGE.test(path);
        const wanted =
            kind === "labeled"
                ? image || LABEL.test(path)
                : image && parts.length > 1 && (parts[0] === "good" || parts[0] === "defect");
        // 以点开头的是系统自己放的（macOS 的 ._0001.jpg）。
        if (!wanted || parts.some((p) => p.startsWith("."))) continue;
        const wrong = parts.map(modelNameError).find((e) => e !== null);
        if (wrong !== undefined) bad ??= `${path} 的名字${wrong}`;
        if (parts.length > MAX_PATH_PARTS) bad ??= `${path} 放得太深，子文件夹最多 3 层`;
        if (file.size > MAX_FILE_BYTES) bad ??= `${path} 超过 64 MB`;
        files.push({ path, file });
        bytes += file.size;
        if (image) images++;
        else labels++;
    }
    let problem = bad;
    if (kind === "good_defect") {
        if (!files.some((f) => f.path.startsWith("good/"))) {
            problem = "要有一个叫 good 的子文件夹放良品图；有缺陷图的放在 defect 里";
        }
    } else if (images === 0) {
        problem = "文件夹里没有图片";
    } else if (labels === 0) {
        problem = "没找到标注：COCO 是一个 .json 文件，YOLO 是每张图一个 .txt 文件";
    }
    if (files.length > MAX_FILES) problem ??= `文件太多，一个数据集最多 ${MAX_FILES} 个`;
    return { name, files, images, labels, bytes, skipped: all.length - files.length, problem };
}

const PROBLEM_TEXT: Record<string, string> = {
    no_labels: "找不到标注文件",
    no_objects: "一个目标都没有标",
    bad_label_file: "标注文件打不开，或者格式不对",
    missing_image: "标注里写的图不在",
    bad_image: "图打不开",
    size_mismatch: "图的尺寸和标注里写的不一样",
    bad_class: "类别名是空的、重复了，或者类别号超出范围",
    bad_box: "框或多边形的数字不对",
    box_outside_image: "框画到图外面去了",
    too_few_images: "图太少，分不出训练用的和验证用的",
};

export function problemText(problem: DatasetProblem): string {
    return PROBLEM_TEXT[problem.code] ?? problem.message;
}

// 问题在哪，例如“labels/0012.txt 第 3 行”；说不出在哪时为空。
export function problemPlace(problem: DatasetProblem): string {
    if (problem.file === null) return "";
    return problem.line === null ? problem.file : `${problem.file} 第 ${problem.line} 行`;
}

// 检查的结果用一两句话说；没检查过时为空。
export function summaryText(dataset: DatasetInfo): string {
    const s = dataset.summary;
    if (s === null) return "";
    if (dataset.kind === "good_defect") {
        return `良品 ${s.good_images} 张，缺陷 ${s.defect_images ?? 0} 张。`;
    }
    const parts = [`共 ${s.images} 张图，其中 ${s.good_images} 张确认没有目标`];
    if ((s.skipped_images ?? 0) > 0) parts.push(`另有 ${s.skipped_images} 张还没标，不会用`);
    const use = s.has_polygons === true ? "标了轮廓，能训练检测和分割" : "只标了框，只能训练检测";
    return `${parts.join("；")}。${use}。`;
}
