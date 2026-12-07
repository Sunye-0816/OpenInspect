# 001 流程 JSON 格式和顺序执行器

- 负责人：待 Max 指定（建议 claude，涉及契约）
- 分支：`claude/001-flow-json`
- 依赖：无

## 目标

能用一个 JSON 文件描述"哪些算子、什么参数、端口怎么连"，并由核心按拓扑顺序执行一遍。

## 要做

1. 定义流程 JSON 格式（节点 ID、算子名、参数、输入端口来源），写进 `docs/ARCHITECTURE.md`。
2. 选一个允许闭源商用的 JSON 库（候选：nlohmann/json，MIT），先登记 `third_party/dependencies.json`。
3. 在核心里实现 `Flow`：加载、校验（算子存在、端口类型匹配、无环）、按拓扑序执行、记录每个算子耗时。
4. `oi_cli run <flow.json> <image>` 跑通 `example.threshold_count`。

## 不做

- 并行执行、图形界面编辑。

## 验收

- [ ] 有环、端口类型不匹配、算子不存在时给出明确错误
- [ ] 三个平台 CI 通过
