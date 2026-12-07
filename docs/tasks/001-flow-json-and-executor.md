# 001 流程 JSON 格式和顺序执行器

- 负责人：claude（Max 2026-12-08 指定）
- 分支：`claude/001-flow-contract`（契约，#8）；实现拆成 3 个 PR：JSON 解析器（#10）、流程执行器（#11）、`oi_cli run`
- 依赖：无

## 目标

能用一个 JSON 文件描述"哪些算子、什么参数、端口怎么连"，并由核心按拓扑顺序执行一遍。

## 要做

1. 定义流程 JSON 格式（节点 ID、算子名、参数、输入端口来源），写进 `docs/ARCHITECTURE.md`；接口写进 `core/include/oi/flow.h`。
   这两项是契约，单独提一个 `[契约]` PR 先给 Max 批准。
2. JSON 解析：核心不依赖任何第三方库（AGENTS.md 第 2 节），所以不引入 JSON 库，而是在 `core/src/` 里自带一个只读的小解析器，
   不出现在契约头文件里。（任务单原来写的“选一个 JSON 库”与 AGENTS.md 冲突，以 AGENTS.md 为准。）
3. 在核心里实现 `Flow`：加载、校验（算子存在、参数合法、端口类型匹配、无环）、按拓扑序执行、记录每个算子耗时。
4. `oi_cli run <flow.json> <image>` 跑通 `example.threshold_count`。不带 OpenCV 编译时 `oi_cli` 只认 PGM/PPM，
   带 OpenCV（`-opencv` 预设）时通过 `oi::cv_imgio` 再支持 PNG、JPEG、BMP。

## 不做

- 并行执行、条件执行、图形界面编辑。

## 验收

- [x] 有环、端口类型不匹配、算子不存在、参数拼错时给出明确错误
- [x] JSON 语法错误报出行号和列号
- [x] `oi_cli run` 能跑示例流程并打印结果和每个节点的耗时
- [x] 三个平台 CI 通过，`python3 tools/check_licenses.py` 通过

## 待确认

- 名字以 `_path` 结尾的参数按流程文件所在目录解析相对路径，这条约定是否合适（见契约 PR）
