# 013 重复精度和节拍统计（oi_cli bench）

- 负责人：antigravity（Max 2026-12-08 在“Antigravity 接下来做哪件事？”的卡片上选了“重复精度和节拍统计工具”）
- 分支：`agy/013-bench-stats`
- 依赖：无。`dev` 预设就能编译和测试；带 OpenCV 的 CTest 在 `dev-opencv` 预设下跑。
- 大小：除测试外超过约 600 行就拆成两个 PR：先统计和 `bench` 子命令，再 `--csv` 和文档。

## 目标

路线图阶段一的关口是“标准件上定位重复精度 ≤ 0.1 像素，节拍 ≤ 200 ms”。要验证它，得把同一个流程在一批图片上
各跑一遍：这批图片是相机对着不动的标准件连续拍的。然后统计每个输出（位姿、直线、圆、测量值）的离散程度和耗时。
本任务给 `oi_cli` 加一个 `bench` 子命令做这件事。相机还没定，先用拍好存盘的图片跑，以后接上采集插件照样能用。

## 现状

- `oi_cli run <流程> <图片>` 只跑一张图，打印各输出、每个节点的耗时和总判定（`apps/oi_cli/main.cpp`）。
- `oi::Flow::run` 的 `FlowRunReport` 已经给出每个节点和整个流程的耗时（不含读图片）。
- 流程加载时每个节点只 `init()` 一次，同一个 `Flow` 可以反复 `run`，每次用新的 `oi::Context`。

## 要做

### 1. 命令行

```
oi_cli bench <流程.json> <图片或目录>... [--plugins <目录>] [--repeat <N>] [--warmup <M>] [--csv <文件>]
```

- 流程的要求和 `run` 相同：有且只有一个 `Image` 类型的输入。
- 图片参数可以给多个，也可以给目录：
  - 目录不递归，只取扩展名（不分大小写）为 `.pgm`、`.ppm`、`.png`、`.jpg`、`.jpeg`、`.bmp` 的文件，按文件名排序。
  - 不带 OpenCV 编译时只取 `.pgm`、`.ppm`。
  - 不取 `.tif`、`.tiff`：`vcpkg.json` 里的 OpenCV 没开 TIFF，读不了。以后要支持，另提契约 PR 加 libtiff。
  - 路径一律按 UTF-8 处理，中文目录名、文件名要能用。
- `--repeat N`：每张图读一次，连着跑 N 次，默认 1，范围 1~1000000。
- `--warmup M`：正式统计前先用第一张图跑 M 次，结果和耗时都不计入，默认 1，范围 0~1000。
- 总共计入 `图片数 × N` 次运行，记作 R。
- 读图片的时间不计入耗时，耗时只取 `FlowRunReport`。
- 某次运行出错，或者某张图读不出来：在标准错误打印 `error: <图片路径>: <原因>`，退出码 1。
- 参数不对（例如 `--repeat 0`、没有图片、目录里没有可用的图片）：打印用法或原因，退出码 1。
- 总判定是 FAIL 不算出错。全部运行成功时退出码为 0，判定结果只体现在统计里。

### 2. 统计哪些量

按流程 `outputs()` 的顺序逐个输出统计，同一个输出里的第 i 个元素在各次运行之间按下标对应：

| 类型 | 字段（单位） |
|---|---|
| `Pose2D`、`std::vector<Pose2D>` | `x_px`、`y_px`（px），`angle_deg`（deg），`score`；有物理坐标时加 `x_mm`、`y_mm`（mm） |
| `std::vector<Line2D>` | p1、p2 中点的 `mid_x_px`、`mid_y_px`（px），p1→p2 的角度 `angle_deg`（deg，公式同找线），`rms`，`score`；有物理坐标时加 `mid_x_mm`、`mid_y_mm`（mm） |
| `std::vector<Circle2D>` | `center_x_px`、`center_y_px`、`radius_px`（px），`rms`，`score`；有物理坐标时加 `center_x_mm`、`center_y_mm`、`radius_mm`（mm） |
| `std::vector<Measurement>` | 按测量名，一个测量一个字段，单位取测量自己的；另计 PASS、FAIL 和不判定的次数 |
| `double`、`std::int64_t` | `value` |
| 其他类型 | 只打印一行 `(not summarized: <类型名>)` |

- 每个字段统计：
  - 参与统计的次数 n（同时打印 R）；
  - 均值 mean，样本标准差 std（除以 n − 1）；
  - 最小值 min、最大值 max，极差 range = max − min。
- 缺失的情况：某次运行里该元素不存在（没找到），或者值不是有限数（例如没找到时的 NaN），就不计入这个字段，
  n 相应变小。n < 2 时 std 打印 `-`。
- 角度字段（`angle_deg`）先展开再统计：以第一个计入的值为参考，之后每个值与参考值的差折算到 (−180, 180] 再加回参考值。
  这样 179.99° 和 −179.99° 算作相差 0.02°。
- 标准差用两遍法或 Welford 算法，不要用 Σx² − n·mean²：坐标大、方差小的时候后者会丢精度。
- 测量值里同一个输出有重名的测量时，第二个起在名字后加 `#<序号>`（从 1 开始）区分。

### 3. 耗时统计

- 每个节点（按执行顺序）和整个流程（`total`）各统计 R 次的：
  - 均值 mean；
  - p50、p95；
  - 最大值 max。
- 百分位用最近秩法：第 ⌈q·R⌉ 小的值（q = 0.5、0.95）。
- 单位 ms，保留 3 位小数。

### 4. 输出格式

除耗时外的数值都保留 4 位小数，`key=value` 写法方便 CTest 用正则检查，例如：

```
flow: 找圆测直径示例
images: 2 file(s), repeat 5, warmup 1, 10 run(s)

find.circles[0]:
  center_x_px (px): n=10/10 mean=64.2520 std=0.0000 min=64.2520 max=64.2520 range=0.0000
  ...
find.measurements:
  diameter (px): n=10/10 mean=64.9969 std=0.0000 min=64.9969 max=64.9969 range=0.0000 pass=10 fail=0 unknown=0

timing (ms, 10 run(s)):
  find (measure.find_circle): mean=0.523 p50=0.520 p95=0.600 max=0.700
  total: mean=0.574 p50=0.570 p95=0.650 max=0.750
```

- 向量输出里每个出现过的下标打印一段，标题为 `<键>[<下标>]:`。从没出现过（每次都是空的）时打印 `<键>: empty in all runs`。
- 不打印每次运行的明细，明细见 `--csv`。

### 5. `--csv <文件>`：逐次明细

- 长格式，表头 `run,image,output,index,field,unit,value`，每次运行每个字段一行：
  - `run` 从 1 开始，不含预热；
  - 耗时行的 `output` 写 `timing`，`index` 留空，`field` 是节点 ID 或 `total`，`unit` 是 `ms`。
- 数值用 `std::locale::classic()` 输出，保留全部有效位（`max_digits10`）。缺失的值不写这一行。
- 文件用 UTF-8 带 BOM 写（Windows 上用 Excel 直接打开不乱码），路径按 UTF-8 打开。
- 字段里有逗号、引号或换行时，按 RFC 4180 加引号。

### 6. 代码放哪里

- 子命令放 `apps/oi_cli/bench.h`、`bench.cpp`，`main.cpp` 只负责分派，并更新用法说明和文件开头的注释。
- 统计和取字段的部分只用标准 C++，单独编成静态库，测试直接链接，照 `oi_cli_netpbm` 的写法：
  - 均值和标准差、百分位、角度展开；
  - 从 `oi::Value` 取出各字段。
- 读图片沿用 `main.cpp` 现有的读法（带 OpenCV 时用 `oi::readImageFile`，否则读 PGM/PPM），可以挪到公共的地方，
  不要复制一份。

### 7. 测试

1. 统计的单元测试（`tests/cli/`，不依赖 OpenCV）：
   - 均值、样本标准差，大均值小方差：
     - 1e6 + {1, 2, 3}/1024（步长在二进制下精确可表示）的 std 和 1/1024 相对误差 < 1e-12，验证算法本身；
     - 1e6 + {0.001, 0.002, 0.003} 的 std 和 0.001 相对误差 < 1e-7。这三个 double 本身的精确标准差是
       0.0009999999892897908，相对误差已有 1.07e-8，上限要比它大；Σx² − n·mean² 在这里会算成 0；
   - n = 1 时 std 为空；
   - 最近秩百分位：R = 1、2、20 时 p50、p95 取哪个值；
   - 角度展开：179.99 和 −179.99 的 range 是 0.02；
   - NaN 不计入；
   - 各类型取字段：位姿、直线、圆，有无物理坐标；
   - 测量重名时加 `#1`。
2. CTest（照 `oi_cli_run_*` 同时检查退出码和输出；`tests/cli/check_cli.cmake` 现在写死了 `run`，可以加一个可选变量
   传任意参数，或者另写一个脚本，现有测试不改）：
   - 不带 OpenCV 也跑：
     - `count_bright.json` + `bright6.pgm`，`--repeat 3`：`bright_pixels (px): n=3/3 mean=6.0000 std=0.0000`，
       并且有 `timing` 和 `total` 两行；
     - 用目录参数跑，目录名用中文：照 `oi_cli_run_chinese_path`，在构建目录里复制一份。
   - 出错的情况：图片不存在、`--repeat 0`、目录里没有可用的图片，退出码都是 1。
   - 带卡尺插件时：
     - 新增一张 `tests/data/cli/step64_shift.pgm`，是把 `step64.pgm` 整体右移 1 像素，自己生成，不用提交脚本；
     - 和 `step64.pgm` 一起用卡尺流程跑，边缘 `x_px` 的 mean 约 31.0、std 约 0.7071、range 约 1.0；
     - 正则给最后一位留出误差。
   - `--csv`：检查文件存在、以 BOM 开头、表头正确、行数等于字段数 × R 加上耗时行。可以在 CMake 脚本里读文件检查。
3. PR 描述贴一段在 Mac 上 Release 编译后跑 `find_circle.json` 示例 `--repeat 1000` 的输出。

### 8. 文档

`docs/ARCHITECTURE.md` 讲 `oi_cli` 的地方加 `bench` 的用法，再写一小段“阶段一关口怎么测”：

- 光照和相机固定，标准件不动，连续拍 30 张以上存盘。
- 用 `oi_cli bench <流程> <目录>` 跑，看位姿 `x_px`、`y_px`（和 `angle_deg`）的 std，对照 0.1 像素。
- 在目标工控机上用 Release 版看 `total` 的 p95 和 max，对照 200 ms。
- 说明这里测的是重复精度（同一个件反复测的离散程度），不是绝对精度。

## 不做

- 自动判定关口是否通过（只输出数据，由人判断）。
- 多目标时按位置配对：现在按下标对应，算子输出的顺序每次可能不同，先不处理。
- 多线程跑、从相机直接采图、图形界面。
- `Detection`、`AnomalyResult`、`Region` 的统计。

## 验收

- [x] `dev` 和 `dev-opencv` 两个预设在 Mac 上编译、测试都通过，CI 三个平台通过
- [x] `python3 tools/check_licenses.py` 通过
- [x] 第 7 条的单元测试和 CTest 都有并通过，中文目录名的用例在 Windows 上也通过
- [x] PR 描述贴出 Mac 上 Release 跑 `find_circle.json --repeat 1000` 的输出（#40）

## 待确认

- 关口的“定位重复精度 ≤ 0.1 像素”按 1σ 算（Max 2026-12-10 定，并要求精度按高的来）：看位姿 `x_px`、`y_px`
  两个方向的 std，取较大的那个对照 0.1 像素。
- 关口的“节拍 ≤ 200 ms”算上采图和传图（Max 2026-12-10 定）。本工具只统计流程本身的耗时，是节拍的一部分；
  现场用同一时钟逐件测触发到结果有效的时间，统计 p95 和 max，对照 200 ms。
  `oi_cli live` 的 `latency_ms` 从图像时间戳起算。GenTL 整帧到齐后才记时，单加曝光会漏算传图。
  详见 [阶段一关口怎么测](../ARCHITECTURE.md#阶段一关口怎么测)。
