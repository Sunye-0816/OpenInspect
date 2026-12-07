# 004 形状匹配提速：只在候选区域建边缘场，关掉计时输出

- 负责人：antigravity（Max 2026-12-08 指定）
- 分支：`agy/004-shape-match-speedup`
- 依赖：任务 002（PR #5，已合并）

## 目标

`locate.shape_match` 精修阶段的耗时和内存只随候选目标个数增长，不再随整张图的大小增长；
产线上每检测一张图，不再往标准输出打印计时信息。

## 现状

Claude 审查 PR #5 时在云端 Linux x64 上测的数字：

| 图像 | 一次 `run()` | 其中 line2Dup 粗匹配 | 内存 |
|---|---|---|---|
| 500 万像素 | 约 313 ms | 约 191 ms | 约 256 MB |
| 2000 万像素 | 约 1.5 s | | 约 904 MB |

粗匹配以外的时间和内存，主要花在 `run()` 里对整张图调用 `Scene_edge::init_Scene_edge_cpu`
（`shape_match_op.cpp` 里构建 `scene` 的那一段）：它给每个像素都分配点和法向量缓冲区，
而 ICP 只用到候选目标附近的一小块。

## 要做

1. **性能测试程序（先做）**：新增 `tests/opencv/bench_shape_match.cpp`，合成 500 万和 2000 万像素的图，
   打印 `init()` 和 `run()` 的耗时，编译成 `oi_shape_match_bench`，**不**加进 ctest（CI 不跑）。
   改代码之前先在 Mac 上测一次现状，最大内存用 `/usr/bin/time -l` 看。
2. **只在候选区域建边缘场**：对 NMS 之后的每个候选，取能包住旋转、缩放后模板的外接矩形，
   四周再留出 ICP 的搜索余量（`max_dist_diff` 再加几个像素），裁到图像范围内，只在这个 ROI 上建 `Scene_edge`；
   ICP 前后做好 ROI 偏移的坐标换算。多个候选的 ROI 重叠时各建各的，先不合并。
3. **关掉 line2Dup 的计时输出**：`third_party/shape_based_matching/line2Dup.cpp` 里的 `Timer::out`
   在每次 `match()` 时打印两次并刷新输出。做一处最小改动，让它默认不输出（例如只有定义了宏 `OI_SBM_TIMING`
   才打印），改动处加 `// OpenInspect:` 注释，并写进 `third_party/shape_based_matching/NOTICE.md` 的修改清单。
   建模板时的两条提示（"too few features" 等）只在 `init()` 时出现，可以不动。

## 不做

- 缩放精修（上游 sim3 分支）、多线程、OpenMP、GPU：以后另开任务。
- 不改 `Pose2D` 和插件参数的含义，不改许可证声明，不改契约文件。

## 验收

- [ ] 现有测试全部通过，精度不变（位置误差 < 0.1 像素、角度误差 < 0.1°）
- [ ] 新增测试：目标靠近图像边缘、ROI 被裁掉一部分时，仍能正确精修
- [ ] 500 万像素单目标：`run()` 里粗匹配以外的部分不超过 20 ms；2000 万像素时内存明显下降。
      PR 描述里贴出改动前后在 Mac 上的耗时和最大内存
- [ ] 正常匹配时不再往标准输出打印
- [ ] 三个平台 CI 通过，`python3 tools/check_licenses.py` 通过

## 待确认

- 无
