// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 用 React Flow 画流程图（只看，不能改）：节点的宽高用 layout.ts 算的固定下来，左边输入端口、右边输出
// 端口，端口按类型上色；连线按来源端口的类型上色，两端类型不一样的画成红色虚线。能缩放、平移、适应窗口。

import "@xyflow/react/dist/style.css";
import {
    type AriaLabelConfig,
    Background,
    Controls,
    type Edge,
    Handle,
    type Node,
    type NodeProps,
    Position,
    ReactFlow,
} from "@xyflow/react";
import { useMemo } from "react";
import type { FlowGraph, NodeView, PortView } from "../flow/graph";
import { nodeSize, placeNodes } from "../flow/layout";
import { isListType, portColor } from "../flow/portTypes";

type FlowNode = Node<{ view: NodeView }, "flow">;

const ARIA_LABELS: Partial<AriaLabelConfig> = {
    "node.a11yDescription.default": "流程里的一个节点。",
    "node.a11yDescription.keyboardDisabled": "流程里的一个节点。",
    "edge.a11yDescription.default": "节点之间的一条连线。",
    "controls.ariaLabel": "缩放",
    "controls.zoomIn.ariaLabel": "放大",
    "controls.zoomOut.ariaLabel": "缩小",
    "controls.fitView.ariaLabel": "适应窗口",
    "controls.interactive.ariaLabel": "锁定",
    "handle.ariaLabel": "端口",
};

// 适应窗口时四周留 24 像素（React Flow 13 的 padding 写数字是像素），最多放大到原大：一两个节点的流程
// 不放得很大。
const FIT_VIEW_OPTIONS = { padding: 24, maxZoom: 1 };

function portTitle(port: PortView): string {
    const lines = [port.label === port.name ? port.name : `${port.label}（${port.name}）`];
    lines.push(`类型：${port.type ?? "不知道（算子没加载）"}`);
    if (port.flowOutput) lines.push("流程输出");
    if (port.problem !== null) lines.push(port.problem);
    return lines.join("\n");
}

function Port({ port, side }: { port: PortView; side: "in" | "out" }) {
    const classes = ["port", `port-${side}`];
    if (port.problem !== null) classes.push("port-problem");
    return (
        <li className={classes.join(" ")} title={portTitle(port)}>
            <Handle
                type={side === "in" ? "target" : "source"}
                position={side === "in" ? Position.Left : Position.Right}
                id={port.name}
                isConnectable={false}
                className={isListType(port.type) ? "handle-list" : undefined}
                style={{ background: portColor(port.type) }}
            />
            <span className="port-label">{port.label}</span>
            {port.flowOutput && <span className="flow-output-mark">输出</span>}
        </li>
    );
}

function FlowNodeView({ data }: NodeProps<FlowNode>) {
    const n = data.view;
    const classes = ["flow-node", `flow-node-${n.kind}`];
    if (n.missing) classes.push("missing");
    return (
        <div className={classes.join(" ")}>
            <div className="flow-node-head" title={n.tooltip}>
                <span className="flow-node-title">{n.title}</span>
                <span className="flow-node-id">{n.subtitle}</span>
            </div>
            {(n.missing || n.sideEffects) && (
                <div className="flow-node-badges">
                    {n.missing && <span className="flow-badge missing">插件没加载</span>}
                    {n.sideEffects && (
                        <span
                            className="flow-badge side-effects"
                            title="运行时会影响外部（写 PLC 等），试跑时不运行"
                        >
                            对外输出
                        </span>
                    )}
                </div>
            )}
            <div className="flow-node-ports">
                <ul className="ports-in">
                    {n.inputs.map((p) => (
                        <Port key={p.name} port={p} side="in" />
                    ))}
                </ul>
                <ul className="ports-out">
                    {n.outputs.map((p) => (
                        <Port key={p.name} port={p} side="out" />
                    ))}
                </ul>
            </div>
        </div>
    );
}

// 放在模块里：每次渲染新建对象的话，React Flow 会重新挂载全部节点。
const NODE_TYPES = { flow: FlowNodeView };

export function FlowCanvas({ graph }: { graph: FlowGraph }) {
    const nodes = useMemo((): FlowNode[] => {
        const positions = placeNodes(graph);
        return graph.nodes.map((view) => ({
            id: view.id,
            type: "flow",
            position: positions.get(view.id) ?? { x: 0, y: 0 },
            data: { view },
            ...nodeSize(view),
            draggable: false,
            selectable: false,
            connectable: false,
        }));
    }, [graph]);
    const edges = useMemo(
        (): Edge[] =>
            graph.edges.map((e) => ({
                id: e.id,
                source: e.source,
                sourceHandle: e.sourceHandle,
                target: e.target,
                targetHandle: e.targetHandle,
                className: e.mismatch ? "type-mismatch" : undefined,
                style: e.mismatch ? undefined : { stroke: portColor(e.type) },
                selectable: false,
                focusable: false,
            })),
        [graph],
    );
    return (
        <ReactFlow
            nodes={nodes}
            edges={edges}
            nodeTypes={NODE_TYPES}
            fitView
            fitViewOptions={FIT_VIEW_OPTIONS}
            minZoom={0.1}
            maxZoom={2.5}
            nodesDraggable={false}
            nodesConnectable={false}
            nodesFocusable={false}
            edgesFocusable={false}
            elementsSelectable={false}
            deleteKeyCode={null}
            forceColorMode="light"
            ariaLabelConfig={ARIA_LABELS}
        >
            <Background gap={16} />
            <Controls showInteractive={false} fitViewOptions={FIT_VIEW_OPTIONS} />
        </ReactFlow>
    );
}
