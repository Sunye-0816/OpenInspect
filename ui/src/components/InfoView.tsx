// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 服务信息：版本、接口版本、插件 ABI、启动时间，以及注册表里的算子、推理后端和相机驱动。

import { useEffect, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { Registry, ServiceInfo } from "../api/types";
import { timeText } from "../text";

interface Column<T> {
    title: string;
    cell(row: T): string | number;
}

function Table<T extends { name: string }>(props: {
    testId: string;
    rows: T[];
    columns: Column<T>[];
    empty: string;
}) {
    if (props.rows.length === 0) return <p className="placeholder">{props.empty}</p>;
    return (
        <table data-testid={props.testId}>
            <thead>
                <tr>
                    {props.columns.map((c) => (
                        <th key={c.title}>{c.title}</th>
                    ))}
                </tr>
            </thead>
            <tbody>
                {props.rows.map((row) => (
                    <tr key={row.name}>
                        {props.columns.map((c) => (
                            <td key={c.title}>{c.cell(row)}</td>
                        ))}
                    </tr>
                ))}
            </tbody>
        </table>
    );
}

const availableText = (available: boolean) => (available ? "能用" : "本机不能用");

export function InfoView({ info }: { info: ServiceInfo }) {
    const [registry, setRegistry] = useState<Registry | null>(null);
    const [error, setError] = useState<string | null>(null);

    useEffect(() => {
        let cancelled = false;
        api.registry().then(
            (r) => {
                if (!cancelled) setRegistry(r);
            },
            (e: unknown) => {
                if (!cancelled) setError(e instanceof ApiError ? describeError(e) : "读注册表出错");
            },
        );
        return () => {
            cancelled = true;
        };
    }, []);

    return (
        <section className="info-view">
            <h2>服务信息</h2>
            <dl className="facts">
                <dt>服务版本</dt>
                <dd data-testid="service-version">{info.service_version}</dd>
                <dt>接口版本</dt>
                <dd data-testid="api-version">{info.api_version}</dd>
                <dt>插件 ABI</dt>
                <dd data-testid="plugin-abi">{info.plugin_abi_version}</dd>
                <dt>启动时间</dt>
                <dd>{timeText(info.started_at)}</dd>
            </dl>
            {error !== null && <p className="error">{error}</p>}
            {registry !== null && (
                <>
                    <h3>算子（{registry.operators.length}）</h3>
                    <Table
                        testId="operators"
                        rows={registry.operators}
                        empty="没有加载算子插件"
                        columns={[
                            { title: "名字", cell: (o) => o.name },
                            { title: "版本", cell: (o) => o.version },
                            { title: "许可证", cell: (o) => o.license },
                            { title: "说明", cell: (o) => o.summary },
                        ]}
                    />
                    <h3>推理后端（{registry.backends.length}）</h3>
                    <Table
                        testId="backends"
                        rows={registry.backends}
                        empty="没有加载推理后端插件"
                        columns={[
                            { title: "名字", cell: (b) => b.name },
                            { title: "版本", cell: (b) => b.version },
                            { title: "优先级", cell: (b) => b.priority },
                            { title: "本机", cell: (b) => availableText(b.available) },
                            { title: "许可证", cell: (b) => b.license },
                        ]}
                    />
                    <h3>相机驱动（{registry.camera_drivers.length}）</h3>
                    <Table
                        testId="camera-drivers"
                        rows={registry.camera_drivers}
                        empty="没有加载相机驱动插件"
                        columns={[
                            { title: "名字", cell: (d) => d.name },
                            { title: "版本", cell: (d) => d.version },
                            { title: "本机", cell: (d) => availableText(d.available) },
                            { title: "许可证", cell: (d) => d.license },
                            { title: "说明", cell: (d) => d.summary },
                        ]}
                    />
                </>
            )}
        </section>
    );
}
