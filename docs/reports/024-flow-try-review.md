# 024 流程编辑器试跑与复审报告

2026-12-12 · 交给 Claude 复审 · 代码基准 [ee306a7](https://github.com/Sunye-0816/OpenInspect/commit/ee306a7644b8c793231fe70eef87af0f22522d23)

[任务 024 第 8 步](../tasks/024-flow-editor.md) 的选图、试跑、结果检查、保存和重新开始运行已在本机走通。此次提交供审查，尚未合并到主分支。没有改动检测服务、插件、接口契约、依赖、CI 或许可证策略。

## 从哪里开始审查

1. 上游 [#128](https://github.com/Sunye-0816/OpenInspect/pull/128) 的头提交是 `b997240`。它的文件树和 Claude 原先第 8b 步的 `3a70742` 完全一致。[原 PR 的 CI](https://github.com/Sunye-0816/OpenInspect/actions/runs/48919736694) 有 12 项通过，结果只适用于该 PR。
2. 从这个起点依次移植 Claude 的 8c1 至 8i，保留原作者和每步的单独提交。[集成部分的差异](https://github.com/Sunye-0816/OpenInspect/compare/b9972408a02f8a9c69611f3dfce2ace0d0a8170a...05a127af8d7ef6651d577cbf8212d8c9e4ffb9c1) 包括试跑面板、样图管理、自动试跑、节点结果、图层、放大、真实服务测试和截图。集成终点 `05a127a` 和 Claude 原分支 `b5123aa` 的树均为 `0462782e83a6a5fd99ffeb19296d4790ed0d3daa`。
3. **建议 Claude 先看 [后续七个修复的差异](https://github.com/Sunye-0816/OpenInspect/compare/05a127af8d7ef6651d577cbf8212d8c9e4ffb9c1...ee306a7644b8c793231fe70eef87af0f22522d23)**。这部分共 13 个文件，新增 517 行、删除 80 行，含回归测试。原 8c1 至 8i 的内容已经包含在这里的集成分支中，请勿再把两套提交重复合入。

## 调试与生产运行的边界

- 浏览器通过现有 HTTP 和 WebSocket 接口访问 `oi_station`。相机、算法、推理和外设均由服务管理。启动中、运行中和停止中仍可编辑，面板禁止试跑和保存。
- 停机后可选留存帧或内存样图。试跑发送当前流程，剔除纯界面位置。自动试跑等待 500 ms，节点移动不会触发推理。服务沿用原有规则，跳过声明 `side_effects` 的算子及依赖其输出的节点。试跑不写流程文件。
- 选中节点可检查耗时、状态、各输出端口和完整原始值。工程师决定保存后，服务检查文件版本并备份旧文件。原有流程未改动时不产生保存。

## 复现与修复

| 提交 | 原现象与验证方法 | 修正后的行为 |
|---|---|---|
| `8fd89a2` | 延迟一次运行快照或停止回复，让新状态先到 | 新的启停状态和按钮不会被旧回复覆盖 |
| `cc7e1b6` | 挂起试跑，关闭重开面板、切图或关闭自动试跑 | 过期结果和报错不写回，取消排队的自动请求 |
| `10a679c` | 放大 33×33 的合成图，中心仅一颗白点 | 定位十字对准像素中心，隐藏图层后恢复白点。修正只影响绘制 |
| `4b07841` | Mac 上模拟 Windows 浏览器时多选失效 | 同时识别 Ctrl 和 Command，保留多选、取消选择和删除断言 |
| `3547600` | 管理员丢锁，另一工程师接手后点完成或切换工位 | 界面已知丢锁就不发送自动解锁请求 |
| `8b65f4a` | 先写入有效数字，再输入 abc 并按 Ctrl+S，或填写非法节点 ID | 阻止用旧值保存及试跑，改正或按 Esc 后恢复 |
| `ee306a7` | 输出 501 个位姿或将检测框移出画面 | 提示叠加上限，展开后可核对完整 501 项，画面外的框不残留标签 |

## 本机验证

macOS 27.2.1 arm64，Node.js 26.13.0，Chrome 158，CMake 4.5.1。服务使用 dev 预设和测试相机。各项在同一份运行代码上执行，报告及架构说明随后补充。

| 检查 | 结果 |
|---|---|
| `cmake --preset dev`、`cmake --build --preset dev`、`ctest --preset dev` | 构建成功，50/50。第一次环境禁止监听本机回环，允许本地测试监听后全量重跑通过 |
| `python3.12 tools/check_licenses.py`、`git diff --check` | 通过，无新增依赖 |
| `ui/` 下 `npm ci --ignore-scripts`、`npm run typecheck`、`npm run format:check`、`npm run build` | 通过。构建仍提示 Node 加载器弃用和 React 运行库指令警告 |
| `npm run test:unit` | 64/64 |
| `npm run e2e -- --workers=3` | 67/67。首次 65/66，保留原断言修复多选，再加一项丢锁回归，全量重跑通过 |
| 4 个模拟工位，每个每秒 10 帧，持续 10 秒 | 1024×750 预览图共收到并绘制 400 帧，长任务记录为 0。仅反映该次浏览器预览测试 |

[真实服务端到端用例](../../ui/tests/e2e/flowStation.spec.ts) 使用临时目录和测试相机取帧，把亮点计数阈值从 100 调到 220，核对试跑结果、试跑前后文件、保存后的新文件和旧备份，上传合成 PGM 试跑，最后重新启动检测。其余异常、乱序和叠加用例使用可控的模拟服务。测试没有连接生产设备。

### 编辑和试跑截图

[截图用例](../../ui/tests/e2e/flowScreenshots.spec.ts) 使用合成零件和固定返回值，检查页面滚动条与节点文字裁切。图中示例尺寸和耗时不代表现场检测表现。点击查看原尺寸。

| 视口 | 编辑 | 试跑 |
|---|---|---|
| 1366×768 | [编辑画面](https://raw.githubusercontent.com/Sunye-0816/OpenInspect/ba21c945d1bdd2a9cc68baf70702b7d85807f493/flow-edit-1366x768.png) | [试跑画面](https://raw.githubusercontent.com/Sunye-0816/OpenInspect/ba21c945d1bdd2a9cc68baf70702b7d85807f493/flow-try-1366x768.png) |
| 1920×1080 | [编辑画面](https://raw.githubusercontent.com/Sunye-0816/OpenInspect/ba21c945d1bdd2a9cc68baf70702b7d85807f493/flow-edit-1920x1080.png) | [试跑画面](https://raw.githubusercontent.com/Sunye-0816/OpenInspect/ba21c945d1bdd2a9cc68baf70702b7d85807f493/flow-try-1920x1080.png) |

## 待复审和现场验收

- 请复核试跑中改参、切图、重启运行及重复点击时的状态隔离，重点看 [TryPanel](../../ui/src/components/TryPanel.tsx) 和 [回归用例](../../ui/tests/e2e/flowTry.spec.ts)。
- 现有解锁接口按工位解析路径，没有按锁实例进行条件释放的参数。若锁定请求尚未返回就离开，可能要等锁自然过期（120 秒）。界面已知丢锁时已停止释放，但客户端无法原子排除请求在途期间持有人变化。建议单独审议契约，见 [服务接口](../api/service-api.md) 第 3.7 节。
- 在目标 Windows 工控机用 Edge 走一遍留帧、改参、试跑、保存、重新运行，并核对备份和真实工件的叠加位置。实体相机、PLC、带 OpenCV 的样图格式及产线精度和节拍均未在本机实测。
- 本次报告只记录本机验证与上游 #128 的 CI。当前集成分支的跨平台结果以对应草稿 PR 的 Checks 为准。请在复审后由 Max 决定合并顺序。
