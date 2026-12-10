# 014 健壮性小修：卡尺尺寸上限、形状匹配越界坐标、bench 总次数

- 负责人：antigravity（Max 2026-12-08 在“定 Antigravity 做完 #41 之后的下一个任务”的卡片上选了“先修小问题，同时起草 ONNX”）
- 分支和 PR：三件事互不相关，分三个 PR，都从最新的 `main` 拉分支，不要叠在一起：
  - `agy/014-edge-sample-cap`：第 1、4 条，可以马上开始；
  - `agy/014-sbm-query-bounds`：第 2 条，可以马上开始；
  - `agy/014-bench-run-cap`：第 3、5 条，等 PR #41 合并后再拉分支（要改的文件 #41 也改了）。

## 目标

修掉审查时记下的三处隐患，顺带补两处测试：

- 卡尺参数取到上限时，`init()` 要申请几十 GB 内存；
- 形状匹配精修时，图外的点在 ARM 上会被当成第 0 列；
- `oi_cli bench` 次数过大时内存不够，程序直接终止。

## 要做

### 1. 卡尺采样尺寸加总像素上限（`plugins/common/` 的 edge_core、`measure.caliper`、`measure_fit`）

现状：`EdgeExtractor::reserve(max_length, max_width, ...)` 按长 × 宽预分配：U16 每像素 2 字节，圆弧卡尺另有两张
float 映射表，每像素共 10 字节。卡尺的 `length`、`width`，找线找圆的 `search_length`、`projection_length` 都允许到
100000，两个都取上限时要申请 20 GB（找圆 100 GB）。Linux 上 `resize` 会把内存逐页写零，进程可能直接被系统杀掉；
其它平台 `init()` 接住 `std::bad_alloc`，返回一条看不懂的 `kInternal`。

- 在 `oi/edge_core.h` 加常量 `kMaxSamplePixels = 16777216`（4096²），注释写明用途。
- `roundSampleDims` 在长、宽各自合法之后，再检查长 × 宽 ≤ `kMaxSamplePixels`。超过时 `extractRect` / `extractArc`
  返回 false。
- `reserve()` 预留的像素数不超过 `kMaxSamplePixels`，超过就按上限预留。这样它自己最多申请约 168 MB。
- `init()` 检查四舍五入后的长 × 宽，超过上限时返回 `kInvalidArgument`。单个参数的范围不变。
  - `measure.caliper`：信息为 `parameters 'length' x 'width' must not exceed 16777216 pixels`。
  - 找线找圆（含 `_fixtured`）：在 `fit_common.h` 的 `parseCommonParams` 里统一检查，信息里的参数名写
    `search_length` 和 `projection_length`。
- 测试：卡尺、找线、找圆各加一个用例。
  - 4096 × 4096 时 `init()` 成功；
  - 4097 × 4096 和 100000 × 100000 时 `init()` 返回 `kInvalidArgument`，信息含 `must not exceed`。

### 2. `Scene_edge::query` 的越界坐标（`third_party/shape_based_matching`）

现状：`cuda_icp/scene/edge_scene/edge_scene.h` 的 `query()` 直接做 `size_t(src_pcd.x + 0.5f)`。插件只过滤了初始的模型点，
ICP 迭代时点会被变换到 ROI 左边或上边之外。

- x + 0.5 落在 (−1, 0) 时，截断成 0，图外的点被当成第 0 列，所有平台都这样。
- x + 0.5 ≤ −1 时，float 转 size_t 是未定义行为。x86 上恰好得到一个很大的数，被当作越界；ARM64（Max 的 Mac、CI 的
  macos-latest）上饱和成 0，又被当成第 0 列。
- NaN 和特别大的数也是未定义行为。

要做的改动：

- 转换前先在 float 上判断。设 `fx = src_pcd.x + 0.5f`、`fy = src_pcd.y + 0.5f`：
  `!(fx >= 0.0f && fy >= 0.0f && fx < float(width) && fy < float(height))` 时置 `valid = false` 并返回。
  写成取反的形式，NaN 也会落到无效。后面原有的转换和判断保留。
- 按 `NOTICE.md` 第 6 节的规矩：改动处标 `// OpenInspect:` 注释，第 6 节加第 5 条，写明改了什么、为什么。
  同时把“仅做以下 4 处”改成 5 处。
- 测试先写，确认修复前失败。新建 `tests/opencv/test_sbm_edge_scene.cpp`，链接 `oi_shape_based_matching_tp`，在
  `tests/CMakeLists.txt` 的 `if(TARGET oi_plugin_locate_shape_match)` 里加。
  - 准备 8 × 8 的 pcd、normal 缓冲区，每个像素都放一个有效点（pcd.x ≥ 0，各不相同）。
  - 直接给 `Scene_edge` 的 `width`、`height`、`pcd_ptr`、`normal_ptr` 赋值，再调用 `query`，检查：
    - 无效（`valid == false`）：(−1.0, 0)、(0, −1.0)、(−3, 2)、(2, −3)、(8.0, 0)、(0, 8.0)、(1e30, 0)、(NaN, 0)；
    - 有效：(0, 0)、(−0.4, 0)、(7.4, 7.4)，并且返回的点和法向就是对应像素放的那个。
  - (−1.0, 0) 在所有平台上修复前都返回有效，所以这个测试在 CI 上就能证明修复前失败。
- 不改匹配和精修的算法。现有形状匹配测试要照样通过；精修结果有变化时，在 PR 里写明变了多少。

### 3. bench 总次数上限（`apps/oi_cli/bench.cpp`）

现状：R = 图片数 × N 没有上限，每个节点和 total 都要 `reserve(R)` 个 double。图片多、N 又大时，`std::bad_alloc` 没人接住，
程序直接终止。

- 展开图片参数之后、加载插件之前，检查 R ≤ 1000000（和 `--repeat` 的上限相同，每个耗时数组最多 8 MB）。
  - 超过时打印 `error: too many runs: <图片数> image(s) x repeat <N> = <R>, must not exceed 1000000`，退出码 1。
  - 用除法比较，避免乘法溢出。
- `docs/ARCHITECTURE.md` 的 bench 说明和 `main.cpp` 开头的注释写上这个上限。
- CTest `oi_cli_bench_too_many_runs`：`bright6.pgm` 给两次，`--repeat 600000`。期望退出码 1，标准错误匹配 `too many runs`。

### 4. 找线找圆补 U16 图像用例（`tests/opencv/test_measure_fit.cpp`）

edge_core 支持 U16，卡尺已有 U16 用例，找线找圆还没有。

- `renderStepLineExact` 和 `renderCircleSupersampled` 加一个位深参数，默认 U8，现有调用不变。
- 找线、找圆各加一个 U16 用例：
  - 灰度 × 257（例如暗 40 × 257、亮 200 × 257），`min_contrast` 也 × 257；
  - 对照真值，误差上限沿用对应的 U8 精度用例。

### 5. bench 统计测试的比较值（`tests/cli/test_bench_stats.cpp`）

1e6 + {0.01, 0.02, 0.03} 那组现在和 0.01 比，上限 1e-9。它能过，是因为这三个 double 本身的精确样本标准差恰好是
0.010000000009313226，和 0.01 只差 9.31e-10，离上限仅 7%。

- 改成和 0.010000000009313226 比，相对误差 < 1e-12。
- 注释写明：这个值是用三个 double 的精确有理数值算出的样本标准差。

## 不做

- 不改卡尺、找线找圆单个参数的范围，不改任何契约文件。
- 形状匹配：不改上游的其它文件，不管 CUDA 版本。
- bench：不改成流式统计（不存每次耗时），百分位仍按全部耗时算。

## 验收

- [ ] 三个 PR 在 Mac 上 `dev` 和 `dev-opencv` 编译、测试都通过，CI 三个平台都通过
- [ ] `python3 tools/check_licenses.py` 通过
- [ ] 第 2 条的测试修复前失败、修复后通过，PR 描述里写一句
- [ ] 每个 PR 描述写明现有测试的结果有没有变化

## 待确认

- 无
