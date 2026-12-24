// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 用 React Flow 画流程图：节点的宽高用 layout.ts 算的固定下来，左边输入端口、右边输出端口，端口按类型上色；
// 连线按来源端口的类型上色，两端类型不一样的画成红色虚线。能缩放、平移、适应窗口。
// 给了 edit 时能改：拖节点、从端口拉线、选中以后按 Delete 删、从算子列表拖进来加节点、点输出端口上的“输出”
// 切换是不是流程输出。改动都交给 edit 的回调，由它改流程内容；这里只管拖动中的位置和选中了哪些。

import "@xyflow/react/dist/style.css";
import {
    type AriaLabelConfig,
    Background,
    type Connection,
    Controls,
    type Edge,
    type EdgeChangeset,
    type FinalConnectionState,
    Handle,
    type Node,
    type NodeChangeset,
    type NodeProps,
    Position,
    ReactFlow,
    type ReactFlowInstance,
} from "@xyflow/react";
import { type DragEvent, type Ref, useImperativeHandle, useMemo, useRef, useState } from "react";
import type { TryNodeResult } from "../api/types";
import type { XY } from "../flow/flowFile";
import type { FlowGraph, NodeView, PortView } from "../flow/graph";
import { nodeSize, placeNodes, type Size } from "../flow/layout";
import { isListType, portColor } from "../flow/portTypes";
import { nodeResultText, SKIPPED_TITLE } from "../flow/tryRun";

// toggleOutput：改流程时点输出端口上的“输出”，切换它是不是流程输出；只看时为 null。插件没加载的算子不给切换：
// 它的输出端口是按引用推出来的，去掉流程输出可能连端口一起不见了。failed：保存时服务加载这个节点出错。
// result：试跑时这个节点的结果，写在节点下面；没试跑过、不在结果里时为 null。
type FlowNode = Node<
    {
        view: NodeView;
        editable: boolean;
        failed: boolean;
        result: TryNodeResult | null;
        toggleOutput: ((port: string) => void) | null;
    },
    "flow"
>;

// 从算子列表拖进画布时 dataTransfer 里放算子名用的类型。
export const OPERATOR_DRAG_TYPE = "application/x-openinspect-operator";

// 改流程的回调。来源键是 <节点ID>.<端口名> 或 input.<名称>。
export interface CanvasEdit {
    // 连不上时说明原因，能连时为 null。
    connectionError(sourceKey: string, target: string, port: string): string | null;
    onConnect(sourceKey: string, target: string, port: string): void;
    // 拖完了或键盘方向键移动了：这些节点的新位置（左上角）；viaKeyboard 为 true 表示键盘方向键触发。
    onMove(positions: ReadonlyMap<string, XY>, viaKeyboard?: boolean): void;
    // 按 Delete 删掉选中的。edges 是连线（目标节点和输入端口），删节点时连着它的线也在里面。
    onDelete(nodes: string[], edges: { target: string; port: string }[]): void;
    // 从算子列表拖进来放下：鼠标所在的位置（流程坐标）。
    onDropOperator(op: string, at: XY): void;
    // 点选、框选改了选中的节点。
    onSelect(nodes: string[]): void;
    // 点了输出端口上的“输出”：切换它是不是流程输出。
    onToggleOutput(node: string, port: string): void;
    // 拉线没连上、要删的里面有删不了的：给人看的原因。
    onReject(reason: string): void;
}

// 给外面用的：画布现在中间的位置（流程坐标），点算子列表加节点时放在这里；把一个节点挪到画布中间（缩放不变），
// 点保存前查出的问题时用。
export interface CanvasHandle {
    viewCenter(): XY;
    reveal(node: string): void;
}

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
const DELETE_KEYS = ["Delete", "Backspace"];
// 和保存、撤销一样同时认 Ctrl 和 Command，不依赖浏览器报告的平台。
const MULTI_SELECT_KEYS = ["Control", "Meta"];

function portTitle(port: PortView): string {
    const lines = [port.label === port.name ? port.name : `${port.label}（${port.name}）`];
    lines.push(`类型：${port.type ?? "不知道（算子没加载）"}`);
    if (port.flowOutput) lines.push("流程输出");
    if (port.problem !== null) lines.push(port.problem);
    return lines.join("\n");
}

const OUTPUT_TOGGLE_TITLE =
    "流程输出：运行结果里带上它，运行画面上显示，总判定也只看流程输出里的测量。点一下切换。";

interface PortProps {
    port: PortView;
    side: "in" | "out";
    editable: boolean;
    toggleOutput: ((port: string) => void) | null;
}

function Port({ port, side, editable, toggleOutput }: PortProps) {
    const classes = ["port", `port-${side}`];
    if (port.problem !== null) classes.push("port-problem");
    return (
        <li className={classes.join(" ")} title={portTitle(port)}>
            <Handle
                type={side === "in" ? "target" : "source"}
                position={side === "in" ? Position.Left : Position.Right}
                id={port.name}
                isConnectable={editable}
                className={isListType(port.type) ? "handle-list" : undefined}
                style={{ background: portColor(port.type) }}
            />
            <span className="port-label">{port.label}</span>
            {side === "out" && toggleOutput !== null ? (
                <button
                    type="button"
                    className={
                        port.flowOutput ? "flow-output-mark nodrag" : "flow-output-mark off nodrag"
                    }
                    aria-pressed={port.flowOutput}
                    title={OUTPUT_TOGGLE_TITLE}
                    onClick={() => toggleOutput(port.name)}
                >
                    输出
                </button>
            ) : (
                port.flowOutput && <span className="flow-output-mark">输出</span>
            )}
        </li>
    );
}

function FlowNodeView({ data, selected }: NodeProps<FlowNode>) {
    const n = data.view;
    const classes = ["flow-node", `flow-node-${n.kind}`];
    if (n.missing) classes.push("missing");
    if (data.failed) classes.push("failed");
    if (selected) classes.push("selected");
    const result = data.result;
    if (result !== null) classes.push(`try-${result.state}`);
    return (
        <div className={classes.join(" ")}>
            {/* 试跑结果写在节点下面（节点之间留着空），不改节点的大小。 */}
            {result !== null && (
                <div
                    className="flow-node-result"
                    title={result.state === "skipped" ? SKIPPED_TITLE : nodeResultText(result)}
                    data-testid={`try-result-${n.id}`}
                >
                    {nodeResultText(result)}
                </div>
            )}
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
                        <Port
                            key={p.name}
                            port={p}
                            side="in"
                            editable={data.editable}
                            toggleOutput={null}
                        />
                    ))}
                </ul>
                <ul className="ports-out">
                    {n.outputs.map((p) => (
                        <Port
                            key={p.name}
                            port={p}
                            side="out"
                            editable={data.editable}
                            toggleOutput={
                                n.kind === "operator" && !n.missing ? data.toggleOutput : null
                            }
                        />
                    ))}
                </ul>
            </div>
        </div>
    );
}

// 放在模块里：每次渲染新建对象的话，React Flow 会重新挂载全部节点。
const NODE_TYPES = { flow: FlowNodeView };

// 连线起点的来源键：流程输入的节点 ID 就是来源键。
function sourceKeyOf(node: string, port: string | null | undefined): string {
    return node.startsWith("input.") ? node : `${node}.${port ?? ""}`;
}

// 只留还在的；没变时返回原来的集合（不触发重新渲染）。
function keepExisting(set: ReadonlySet<string>, exists: ReadonlySet<string>): ReadonlySet<string> {
    const kept = [...set].filter((id) => exists.has(id));
    return kept.length === set.size ? set : new Set(kept);
}

interface Props {
    graph: FlowGraph;
    edit: CanvasEdit | null;
    // 选中的节点（可能含已经删掉的，按现在的节点筛）；由外面管，参数面板跟着它。
    selected: ReadonlySet<string>;
    // 保存或试跑加载时服务报错的节点集合，标红；没有时为空或 null。
    failed?: ReadonlySet<string> | null;
    // 试跑结果，按节点 ID；没试跑时为 null。
    results?: ReadonlyMap<string, TryNodeResult> | null;
    ref?: Ref<CanvasHandle>;
}

export function FlowCanvas({ graph, edit, selected, failed = null, results = null, ref }: Props) {
    const editable = edit !== null;
    // 节点里的按钮用最新的回调，免得每次渲染都重建全部节点。
    const latestEdit = useRef(edit);
    latestEdit.current = edit;
    const instance = useRef<ReactFlowInstance<FlowNode> | null>(null);
    const wrapper = useRef<HTMLDivElement>(null);
    useImperativeHandle(
        ref,
        () => ({
            viewCenter(): XY {
                const box = wrapper.current?.getBoundingClientRect();
                if (box === undefined || instance.current === null) return { x: 0, y: 0 };
                return instance.current.screenToFlowPosition({
                    x: box.left + box.width / 2,
                    y: box.top + box.height / 2,
                });
            },
            reveal(id: string) {
                const i = instance.current;
                const n = i?.getNode(id);
                if (i === null || n === undefined) return;
                const w = n.measured?.width ?? n.width ?? 0;
                const h = n.measured?.height ?? n.height ?? 0;
                void i.setCenter(n.position.x + w / 2, n.position.y + h / 2, { zoom: i.getZoom() });
            },
        }),
        [],
    );
    // 拖动中的节点位置；拖完或键盘方向键移动时交给 edit.onMove，流程内容改好以后清掉。
    const [dragging, setDragging] = useState<ReadonlyMap<string, XY>>(new Map());
    const draggingRef = useRef<ReadonlyMap<string, XY>>(new Map());
    // React Flow 量出来的节点大小。每次给的节点都是新对象，不带上 measured 的话 React Flow 会扔掉量好的
    // 端口位置重新量，量好之前连线画不出来（每改一下连线闪一下），拉线也找不到端口。要放在状态里，量好了就再画
    // 一遍：量好时正好在重画的话，端口位置已经被没带 measured 的那一遍扔掉了，要带上它 React Flow 才会再量。
    const [measured, setMeasured] = useState<ReadonlyMap<string, Size>>(new Map());
    const [selectedEdges, setSelectedEdges] = useState<ReadonlySet<string>>(new Set());

    // 节点、连线删掉了，或者不能改了：选中的跟着去掉。
    const nodeIds = useMemo(() => new Set(graph.nodes.map((n) => n.id)), [graph]);
    const edgeIds = useMemo(() => new Set(graph.edges.map((e) => e.id)), [graph]);
    const shownNodes = editable ? keepExisting(selected, nodeIds) : new Set<string>();
    const shownEdges = editable ? keepExisting(selectedEdges, edgeIds) : new Set<string>();

    const positions = useMemo(() => placeNodes(graph), [graph]);
    const nodes = useMemo(
        (): FlowNode[] =>
            graph.nodes.map((view) => ({
                id: view.id,
                type: "flow",
                position: dragging.get(view.id) ?? positions.get(view.id) ?? { x: 0, y: 0 },
                data: {
                    view,
                    editable,
                    failed: failed?.has(view.id) ?? false,
                    result: results?.get(view.id) ?? null,
                    toggleOutput: editable
                        ? (port: string) => latestEdit.current?.onToggleOutput(view.id, port)
                        : null,
                },
                ...nodeSize(view),
                measured: measured.get(view.id),
                draggable: editable,
                selectable: editable,
                connectable: editable,
                // 流程输入也算能删：这样按 Delete 时 onBeforeDelete 才看得到它，好说明为什么不删。
                deletable: editable,
                selected: shownNodes.has(view.id),
            })),
        [graph, positions, dragging, measured, editable, shownNodes, failed, results],
    );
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
                selectable: editable,
                focusable: false,
                deletable: editable,
                selected: shownEdges.has(e.id),
            })),
        [graph, editable, shownEdges],
    );

    function onNodesChange(changes: NodeChangeset<FlowNode>) {
        let moved: Map<string, XY> | null = null;
        let committed: Map<string, XY> | null = null;
        let selection: Set<string> | null = null;
        const sizes = new Map<string, Size>();
        const modalOpen = document.querySelector("dialog[open]") !== null;
        for (const c of changes) {
            if (c.type === "dimensions" && c.dimensions !== undefined) {
                sizes.set(c.id, c.dimensions);
            } else if (c.type === "position" && c.position !== undefined) {
                if (modalOpen) continue;
                if (c.dragging === true) {
                    moved ??= new Map(draggingRef.current);
                    moved.set(c.id, c.position);
                } else {
                    // 鼠标拖动结束（dragging: false）或键盘方向键移动：写进流程位置并记进撤销历史。
                    committed ??= new Map();
                    committed.set(c.id, c.position);
                }
            } else if (c.type === "select") {
                selection ??= new Set(shownNodes);
                if (c.selected) selection.add(c.id);
                else selection.delete(c.id);
            }
        }
        if (sizes.size > 0) setMeasured((old) => new Map([...old, ...sizes]));
        if (committed !== null) {
            const viaKeyboard = [...committed.keys()].every((id) => !draggingRef.current.has(id));
            draggingRef.current = new Map();
            setDragging(new Map());
            edit?.onMove(committed, viaKeyboard);
        } else if (moved !== null) {
            draggingRef.current = moved;
            setDragging(moved);
        }
        if (selection !== null) edit?.onSelect([...selection]);
    }

    function onEdgesChange(changes: EdgeChangeset<Edge>) {
        let selection: Set<string> | null = null;
        for (const c of changes) {
            if (c.type !== "select") continue;
            selection ??= new Set(shownEdges);
            if (c.selected) selection.add(c.id);
            else selection.delete(c.id);
        }
        if (selection !== null) setSelectedEdges(selection);
    }

    function onNodeDragStop() {
        const pending = draggingRef.current;
        draggingRef.current = new Map();
        setDragging(new Map());
        if (pending.size > 0) edit?.onMove(pending, false);
    }

    function isValidConnection(c: Edge | Connection): boolean {
        if (edit === null || c.targetHandle == null) return false;
        return (
            edit.connectionError(
                sourceKeyOf(c.source, c.sourceHandle),
                c.target,
                c.targetHandle,
            ) === null
        );
    }

    function onConnect(c: Connection) {
        if (edit === null || c.targetHandle == null) return;
        edit.onConnect(sourceKeyOf(c.source, c.sourceHandle), c.target, c.targetHandle);
    }

    // 拉到一个端口上但连不上：说明原因。
    function onConnectEnd(_e: MouseEvent | TouchEvent, state: FinalConnectionState) {
        if (edit === null || state.isValid !== false) return;
        if (state.fromHandle === null || state.toHandle === null) return;
        const [from, to] =
            state.fromHandle.type === "source"
                ? [state.fromHandle, state.toHandle]
                : [state.toHandle, state.fromHandle];
        if (from.type !== "source" || to.type !== "target" || to.id == null) {
            edit.onReject("连不上：要从输出端口（右边）连到输入端口（左边）");
            return;
        }
        const reason = edit.connectionError(sourceKeyOf(from.nodeId, from.id), to.nodeId, to.id);
        if (reason !== null) edit.onReject(`连不上：${reason}`);
    }

    // 流程输入不删；有模态对话框开着时不响应删除快捷键；React Flow 把连着要删的节点的线也放进来了，
    // 连着流程输入的线只删选中的。
    async function onBeforeDelete({ nodes: n, edges: e }: { nodes: FlowNode[]; edges: Edge[] }) {
        if (document.querySelector("dialog[open]") !== null) return { nodes: [], edges: [] };
        if (n.some((x) => x.data.view.kind === "input")) {
            edit?.onReject("流程输入对应工位的相机，不能删");
        }
        const kept = n.filter((x) => x.data.view.kind === "operator");
        const gone = new Set(kept.map((x) => x.id));
        return {
            nodes: kept,
            edges: e.filter((x) => x.selected === true || gone.has(x.source) || gone.has(x.target)),
        };
    }

    function onDelete({ nodes: n, edges: e }: { nodes: FlowNode[]; edges: Edge[] }) {
        edit?.onDelete(
            n.map((x) => x.id),
            e.map((x) => ({ target: x.target, port: x.targetHandle ?? "" })),
        );
    }

    function onDragOver(e: DragEvent) {
        if (edit === null || !e.dataTransfer.types.includes(OPERATOR_DRAG_TYPE)) return;
        e.preventDefault();
        e.dataTransfer.dropEffect = "copy";
    }

    function onDrop(e: DragEvent) {
        const op = e.dataTransfer.getData(OPERATOR_DRAG_TYPE);
        if (edit === null || op === "" || instance.current === null) return;
        e.preventDefault();
        edit.onDropOperator(
            op,
            instance.current.screenToFlowPosition({ x: e.clientX, y: e.clientY }),
        );
    }

    return (
        <ReactFlow
            ref={wrapper}
            nodes={nodes}
            edges={edges}
            nodeTypes={NODE_TYPES}
            onInit={(i) => {
                instance.current = i;
            }}
            onNodesChange={onNodesChange}
            onEdgesChange={onEdgesChange}
            onNodeDragStop={onNodeDragStop}
            isValidConnection={isValidConnection}
            onConnect={onConnect}
            onConnectEnd={onConnectEnd}
            onBeforeDelete={onBeforeDelete}
            onDelete={onDelete}
            onDragOver={onDragOver}
            onDrop={onDrop}
            fitView
            fitViewOptions={FIT_VIEW_OPTIONS}
            minZoom={0.1}
            maxZoom={2.5}
            nodesDraggable={editable}
            nodesConnectable={editable}
            nodesFocusable={editable}
            edgesFocusable={false}
            elementsSelectable={editable}
            multiSelectionKeyCode={MULTI_SELECT_KEYS}
            deleteKeyCode={editable ? DELETE_KEYS : null}
            forceColorMode="light"
            ariaLabelConfig={ARIA_LABELS}
        >
            <Background gap={16} />
            <Controls showInteractive={false} fitViewOptions={FIT_VIEW_OPTIONS} />
        </ReactFlow>
    );
}
