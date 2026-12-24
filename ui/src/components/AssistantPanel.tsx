// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页右边的“标注助手”：选模型、打开、关掉，没开成时说原因。没有助手照样能手画。

import type { Assist } from "../annotate/useAssist";

const MODEL_TEXT: Record<string, string> = {
    "sam2.1-tiny": "SAM 2.1 tiny（快）",
    "sam2.1-base-plus": "SAM 2.1 base-plus（准一点）",
    sam3: "SAM 3（大，最好有显卡）",
};

const MISSING_TEXT = {
    assist: "还没有助手用的权重。到“模型”页的“权重和转换”里下载 sam2.1-tiny（约 156 MB），再回来点选。没有助手也能手画。",
    find: "找相同的要用 SAM 3，还没有它的权重。它要自己向 Meta 申请，批准以后到“模型”页的“权重和转换”里从文件导入。没有它可以用“点选”一个一个点。",
};

export function AssistantPanel({ assist }: { assist: Assist }) {
    const { assistant, find, tool } = assist;
    const { state, device, models, model, error } = assistant;
    const missing = models !== null && models.length === 0 && state === "off";
    return (
        <section className="annotate-assistant" aria-label="标注助手" data-state={state}>
            <h3>标注助手</h3>
            {missing && <p>{MISSING_TEXT[tool ?? "assist"]}</p>}
            {!missing && (
                <div className="annotate-assistant-model">
                    <select
                        aria-label="助手用的模型"
                        value={model ?? ""}
                        disabled={models === null}
                        onChange={(e) => assistant.start(e.target.value)}
                    >
                        {model !== null && !models?.some((m) => m.id === model) && (
                            <option value={model}>{MODEL_TEXT[model] ?? model}</option>
                        )}
                        {models?.map((m) => (
                            <option key={m.id} value={m.id}>
                                {MODEL_TEXT[m.id] ?? m.id}
                            </option>
                        ))}
                    </select>
                    {state === "off" ? (
                        <button
                            type="button"
                            disabled={model === null && error === null}
                            onClick={() => assistant.start()}
                        >
                            打开
                        </button>
                    ) : (
                        <button type="button" onClick={assistant.stop}>
                            关掉
                        </button>
                    )}
                </div>
            )}
            {state === "starting" && (
                <p role="status">正在打开，要几秒到一分钟。先点也行，打开以后接着算。</p>
            )}
            {state === "ready" && (
                <p role="status">
                    {device === "cpu"
                        ? "打开了，用处理器算：换一张图、换一块地方要等一会儿，之后每点一下很快。"
                        : "打开了，用显卡算。"}
                </p>
            )}
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                </p>
            )}
            {tool === "find" && !missing && (
                <label title="目标很小时，放大到看得清再框，只找这一块更准">
                    <input
                        type="checkbox"
                        checked={find.onlyVisible}
                        onChange={(e) => find.setOnlyVisible(e.target.checked)}
                    />
                    只找屏幕上看得见的这一块
                </label>
            )}
        </section>
    );
}
