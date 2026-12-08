# 012 几何测量：点、线、圆之间的距离、夹角和交点

- 负责人：antigravity（Max 2026-12-08 让 Claude 给闲着的 Antigravity 找活）
- 分支：`agy/012-geometry-measure`
- 依赖：任务 011 的契约 PR #31（`Line2D`、`Circle2D`）。#31 合并前可以先从 `agy/011-geometry-types` 拉分支开工，
  PR 的 base 设成那个分支；#31 合并后 rebase 到 `main`，base 改回 `main`。不依赖 OpenCV，`dev` 预设就能编译和测试。
  任务 011 剩下的两步（卡尺边缘提取挪进公共代码、找线找圆插件）优先，等合并、等 CI 的空档做本任务。
- 大小：除测试外超过约 600 行就拆成两个 PR：先四个出测量值的算子，再交点、圆心两个算子和文档。

## 目标

找线、找圆、形状匹配和卡尺给出的是几何元素，产线要判的是尺寸：两条边的宽度、两条边的夹角、孔到边的距离、
两个孔的间距、角点位置。本任务加一组只做几何计算的算子，把这些元素组合成带公差判定的测量值。

## 现状

- `measure.find_line`、`measure.find_circle`（任务 011）输出 `std::vector<Line2D>`、`std::vector<Circle2D>`；
  `locate.shape_match` 输出位姿、卡尺输出边缘点，都是 `std::vector<Pose2D>`。
- 这些类型都同时带像素坐标和可选的测量平面毫米坐标（`has_physical`）。
- 现在没有任何算子能算两个元素之间的关系。

## 要做

### 1. 插件 `plugins/measure_geometry/`（编译成 `oi_plugin_measure_geometry`）

只依赖核心，放在 `plugins/CMakeLists.txt` 的 OpenCV 判断外面（和 `calib_to_world` 一样）。许可证 `Apache-2.0`。
一个插件注册六个算子：

| 算子 | 输入 | 输出 | 测量值 |
|---|---|---|---|
| `measure.distance_point_point` | `points_a`、`points_b` | `measurements` | 两点距离 |
| `measure.distance_point_line` | `points`、`lines` | `measurements` | 点到直线的距离 |
| `measure.distance_line_line` | `lines_a`、`lines_b` | `measurements` | 两条（接近平行的）直线的距离 |
| `measure.angle_line_line` | `lines_a`、`lines_b` | `measurements` | 两条直线的夹角 |
| `measure.intersect_line_line` | `lines_a`、`lines_b` | `points` | 无（输出交点） |
| `measure.circle_centers` | `circles` | `points` | 无（输出圆心） |

- 点的输入输出都是 `std::vector<Pose2D>`，直线是 `std::vector<Line2D>`，圆是 `std::vector<Circle2D>`，
  测量值是 `std::vector<Measurement>`（总是一项）。
- 前五个算子的每个输入用一个下标参数选第几个元素：`index_a`、`index_b`（两个输入同类时），或 `point_index`、
  `line_index`。int，默认 0，范围 0~1000。`measure.circle_centers` 没有参数，把每个圆按顺序转成一个点。
- 圆心距、孔到边的距离这类测量：先用 `measure.circle_centers` 把圆心变成点，再接点的算子，不另做圆的距离算子。

### 2. 参数（四个出测量值的算子共有）

| 参数 | 类型和默认值 | 含义 |
|---|---|---|
| `space` | string，`image` | `image` 用像素坐标算，距离单位 `px`；`plane` 用测量平面的毫米坐标算，距离单位 `mm` |
| `name` | string，`distance` / `angle` | 输出的测量名 |
| `lower`、`upper` | double，0 | 公差。两个都是 0 表示不判定；距离的单位跟着 `space` 走，角度总是度 |

- 判定规则和卡尺一致（见 `plugins/measure_caliper` 的 `makeValidMeasurement`）：两个都是 0 时 `kUnknown`，
  否则 `lower ≤ 值 ≤ upper` 为 PASS，不然 FAIL；`lower > upper` 在 `init()` 里报错。
- `measure.distance_point_line` 另有 `signed`（bool，默认 false）；`measure.angle_line_line` 另有
  `range`（string，`acute` 或 `directed`，默认 `acute`）。
- `measure.intersect_line_line` 只有两个下标参数，没有 `space`、`name` 和公差：交点的像素和毫米坐标都算（见第 3 条）。
- 字符串取值不对在 `init()` 里报 `kInvalidArgument`，消息写明参数名。

### 3. 怎么算（写进各算子的 `OperatorInfo::summary`）

用 `space` 选定的坐标：`image` 用 `x_px/y_px`、`p1_px/p2_px`、`center_px`；`plane` 用对应的 `_mm` 字段。
直线 L 的方向 u = (p2 − p1)/‖p2 − p1‖，右法向 n = (−u_y, u_x)（在图像上看是从 p1 望向 p2 时的右手边，
和找线卡尺的搜索方向一致）。点 P 到 L 的有符号距离 s(P, L) = (P − p1)·n。

- 两点距离：‖A − B‖。
- 点到直线：`signed` 为 false 时 |s(P, L)|，为 true 时 s(P, L)。
- 两条直线的距离：(|s(mid_A, B)| + |s(mid_B, A)|) / 2，mid 是线段中点。只适合接近平行的两条线，summary 里写明。
- 夹角：u_A 到 u_B 的转角 θ = atan2(−(u_A × u_B), u_A·u_B)（图像上逆时针为正，和 `Pose2D::angle_deg` 一致）。
  测量平面坐标系和图像同手性（见 `docs/ARCHITECTURE.md` 的 `oi_cli calibrate`），所以 `plane` 时用同一个公式，
  正负号和图像上一致。`directed` 输出 θ，范围 (−180, 180]；`acute` 输出不考虑方向的锐角，范围 [0, 90]。
- 交点：两条直线（不是线段）的交点。像素坐标总是算；两条线都有毫米坐标时再用毫米坐标算一次填 `x_mm`、`y_mm`，
  `has_physical` 为 true。`angle_deg` 填 A 在图像上的方向角，`scale` 为 1，`score` 取两条线 `score` 的较小值。
  两条线平行（|sin θ| < 1e-9）时 `points` 为空。
- 圆心：`center_px` → `x_px`、`y_px`；有毫米坐标时 `center_mm` → `x_mm`、`y_mm`；`angle_deg` 为 0，`scale` 为 1，
  `score` 沿用圆的 `score`。没找到圆（输入为空）时输出为空。

**找不到不是错误**：下标超出输入的长度（比如上游没找到线），或者 `space` 为 `plane` 而用到的元素没有毫米坐标时，
`run()` 返回 OK，测量值为 NaN、判定 FAIL，`points` 为空。只有端口个数、类型不对这类问题才返回错误。

### 4. 测试（`tests/plugins/test_measure_geometry.cpp`，不依赖 OpenCV，数据在代码里构造）

照 `tests/plugins/test_calib_to_world.cpp` 的做法，用编译定义把插件路径传给测试、运行时加载插件。

1. 两点距离 3-4-5；点到直线的有符号距离，正负号符合第 3 条（水平向右的线，下方的点为正）。
2. 两条平行线相距 12.5 时距离为 12.5（误差 < 1e-12），方向相同、相反都一样；两条线差 1° 时结果符合公式。
3. 夹角：多组角度（含 179° 和 −179° 跨过 ±180°）的 `directed` 与 `acute` 都对；交换 A、B 后 `directed` 变号。
4. 交点位置正确；两条线都有毫米坐标时毫米交点也正确；平行时 `points` 为空。
5. `circle_centers` 接 `distance_point_point` 算两个孔的间距；`space` 为 `plane` 时用毫米坐标。
6. 下标超出范围、输入为空、`plane` 下缺毫米坐标：NaN 加 FAIL；公差 PASS、FAIL、不判定各一例；参数错误报错。
7. 用 `oi::Flow::fromJson` 跑一个流程：流程输入声明成 `std::vector<Line2D>`、`std::vector<Circle2D>`，
   接 `circle_centers`、`distance_point_line` 和 `angle_line_line`，确认端口类型都能通过校验、结果正确。
8. 如果任务 011 的找线插件已经合并：`oi_cli` 加一个示例流程，在合成的 PGM 上找两条边、测宽度，并加 CTest。
   还没合并就跳过这一条，在 PR 里写明。

### 5. 文档

`docs/ARCHITECTURE.md` 加一节几何测量：六个算子、`space` 的含义、有符号距离和夹角的约定，以及
“先用 `circle_centers` 把圆心变成点”的用法。

## 不做

- 线段之间的最近距离、点到线段的距离（只算到无限长的直线）。
- 圆弧、椭圆，以及一个算子同时出多个测量值。
- 形状匹配位姿的角度换算到测量平面（以后另开任务）。

## 验收

- [ ] 第 4 条的测试都有并通过，数值误差 < 1e-9
- [ ] Mac 上 `ctest --preset dev` 和 `ctest --preset dev-opencv` 通过，CI 三个平台通过，`python3 tools/check_licenses.py` 通过

## 待确认

- 无
